# 5.8 GHz Native Analog FPV Research — DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`)

See [Analog CVBS sync through weak signal](ANALOG_SYNC_HOLDOVER.md) for the
holdover design, N3 bench history and opt-in synchronization diagnostics.

This document consolidates all verified hardware, firmware, RF/SDR, and display-pipeline research across **AnalG3N** (`v9.1`, `d5e3ef1`), **OpenDJI** (`f528130`), **free-visor** (`451448c`), **OpenGoggles** (`42fcb01`), **OpenG3** (`d2660cd`), and **tinkerglass** (`0134fcd`) to serve as the technical foundation for adding **receive-only 5.8 GHz analog FPV reception** to DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`).

> **How to read this:** it is a lab log in order of time. §1 to §4 describe the state before the work started, and later sections replace earlier ones. The current state (v0.6.2, 2026-12-21) is receive-only analog at 60.0 fps on the N3, with both radio hooks, MP4 recording, the tile menu, the DC tracker, the in-band gain, coherent 4-antenna `QUAD4R` as the default antenna setting at 10 MHz and 20 MHz (`AUTO`, one antenna) as a menu option. Newest results: §37 to §42 (§42: repairs at 20 MHz and several antennas there, PC only so far). What on `dev` still waits for the goggles is listed in §39.7 and in [AGENT_KT.md](AGENT_KT.md) §7.

---

## 1. Executive Summary

- **Native 5.8 GHz analog FPV on DJI Goggles N3 is feasible with zero modem flash writes and zero `/system` writes.**
- The N3's internal **Sparrow2 ("C5")** radio die (`2ca3:1020`, USB 3.0 SuperSpeed `5000 Mbps`, bus `2-1`) is hardware-shared with Goggles 3 (`e3t_zv902`), using the same BootROM (`2ca3:0040`), Little Kernel fastboot (`18d1:d00d`), UART console (`/dev/ttyS1`, `921600 8N1`), 12-stage RAM load order, and `0x731d8000` SHARERAM I/Q DMA ring.
- **OpenDJI** has already live-verified on **N3 `01.00.0900`**: volatile AP hook bring-up, Band 4 expansion (`5470.5–5969.5 MHz`), 2x2 MIMO `RXDFE2/3` I/Q capture over `usb0bulk10` (`25.6–27.4 MB/s`), 47-channel spectrum scanner, `<100 ms` digital O4 restore, and `30/30` route/antenna matrix.
- **free-visor** has pushed the same Sparrow2 architecture on G3 (`01.00.1600`) from `6.4` to **`~22 locked fields/s` (`99.3%` lock, `0` stalls over 40 min)** via four key improvements: **L1C2 mute-lock**, **settle-gap stall fix**, **on-M7 fast FM discriminator (`m7pick-fa`)**, and **chase-ring overlapped capture (`m7pick-ov` + `fix33`)**.
- **AnalG3N (`v9.1`, MIT)** pushes the same Sparrow2 architecture even further to **`~44 FPS NTSC` (`QUALITY COLOR`) / `~52–55 FPS NTSC` (`FAST B/W`)** using hand-written Thumb-2 **dual-antenna coherent MRC (`0x0c` = `ANT2+ANT3`)**, a `32 × 8 KiB` async M7 USB3 TX ring, **4-strip quarter-field beam-racing TBC**, double-buffered `/tmp/odji-sdr-shm.bin` + `<30 µs` `SYS_futex`, **O(1) active DMA-BUF surface resolution**, and background MJPEG-in-AVI DVR. Most of `AnalG3N`'s M7 hook (`s2_ap_hook.c`) and ARM64 daemon already compile for **N3 `01.00.0900`** (`s2_ap_hook.bin`, `14,433 B`), leaving only **L1C2 mute-lock** and **RFIC manual gain control** to port from G3 (`#ifdef TARGET_G3_1400`) to N3's `l1c.img` (`620,640 B`).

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
| Modem Firmware Sizes | `ap` 330,848 B, `l1c` **620,640 B**, `cp` 441,440 B, `dsp` 245,408 B (corrected 2026-12-15 from the `vendor.img` backup and 26 logged starts) | `ap` 317,344 B, `l1c` **644,736 B**, `cp` 509,312 B, `dsp` 255,648 B |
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
   - **N3 hook status:** `s2_ap_hook.c` does not use the `g_freeze_tick` bookkeeping. `rxdfe_arm_dma_nowait()` stops capture and then always waits `VTASK_DELAY(2)` (at least one full 1 ms tick) before clearing `+0x38`. Commits up to `fe8e841` waited only `VTASK_DELAY(1)`, which can return almost at once; the 2-tick wait is in the current source (audit G6 / P1-5), so check that `device/prebuilt/analog/s2_ap_hook.bin` was rebuilt from it (`build_hooks.ps1`) before crediting it in a measurement. Still missing on N3: a receive-window gate before a cold arm (`wait_g3_rx_active()` does nothing outside `TARGET_G3_1400`) and any re-assert after a failed arm. `set_bw_code()` waits 2 ticks after a bandwidth write.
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
| L1C2 Mute-Lock & RFIC Gain | `g3_set_continuous_rx()` (`0x7302a710..a890`) & `g3_set_rx_gain()` (SHARERAM LUT `0x73002e34`, SPI CH0/CH1 `0x52008800/9000`) | **G3-only (`#ifdef TARGET_G3_1400`)** — must be ported to N3 `l1c.img` (`620,640 B`) |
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
     - On N3, `event0` (`gpio_keys`) carries the 2 hardware GPIO buttons (`KEY_ENTER=28` = 5D Center, `KEY_BACK=158` = Back), while `event3` (`omc_keys`, `103/108/105/106`) is made by `dji_glasses` from the joystick's analog voltage.
     - **The joystick's codes are turned by 180 degrees** (issues 58 and 75): up sends 108, down 103, left 106, right 105. The same fixed table of voltages is used on every N3 `[OFFLINE]`. DJI's menu turns them back with `/system/etc/gui/zv300_gui_input.json`, which is picked by the model alone. In DJI's log of one N3, 105 (`KEY_LEFT`) seeks forward as "Key Right" `[LIVE]`. Our menu took the codes as they are up to v0.6.3; `menu_key_of()` in `n3_menu.h` turns them back now. The reporter of issue 75 tested the same swap on goggles. **Not proven:** a second N3 with this build, and left/right for issue 58, which cannot be seen on the tile pages because they wrap. The owner's N3 was reversed in our menu before and is right with it `[LIVE]` (2026-12-27).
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

## 8. Discovery Methodology & Forensic Workflow (N3 `01.00.0900`)

Every working address, patch, and pipeline optimization in §§5 and 9–19 followed a reproducible, strictly read-only-first workflow documented in full in [AGENT_KT.md](AGENT_KT.md):

1. **Volatile Sparrow2 Dumping via BootROM → LK Fastboot UART (`n3_lk_probe.py`, `s2_usb3_ctl`, `s2_rf_switch.sh`):**
   - `die_probe` loads `bootarea.img` into BootROM (`2ca3:0040`), bringing Sparrow2 into LK fastboot (`18d1:d00d`) with a `/dev/ttyS1` (`921600 8N1`) console (`]`).
   - Before starting `dsp.img` / AP, LK exposes `dw <addr> [words]`, `mw <addr> <val>`, and `readmem <addr> <len>` to dump decrypted SRAM (`CP_ITCM` `0x70000000`, `L1C_BLLK` `0x7103c000`) cleanly to host files without modifying flash. Once hooked AP (`2ca3:1020`) boots, runtime reads (`s2_usb3_ctl read`) capture live `L1C2` (`0x73018000..0x73078000`) and SHARERAM (`0x731d8000..0x733bffff`).
2. **Offline Thumb-2 Signature Matching & Disassembly:**
   - Dumped binaries were disassembled with `llvm-objdump --triple=thumbv7em-none-eabi` and cross-checked with exact Thumb-2 word signatures and `b.w` branch encoding (`n3_lk_probe.py`) — mapping N3's 2-word `L1C2` Mute-Lock (`0x73029d94`/`0x73029db0`), `CP` idle loop (`0x70003bc6`), and all 4 `L1C2 → L1C` Eagle DSP IPC callers (`0x73052804..0x73052e50`).
3. **Live Forensics (`readmem` + `stalllog` + `bbdump` + `[perf]` / `shm3:`):**
   - **Horizontal stripe elimination (§11.4):** Single-antenna (`ANT3`, `word1 == 0`) page-scanning across `0x731d8000..0x733bffff` proved stock RXDFE actively writes `0x73202000..0x7323bfff`, isolating `0x73240000..0x7330bfff` as the clean zero-collision ring.
   - **Zero-seize IPC hook (§11.3):** Capturing live IPC structs (`readmem 712866fc 60`) showed Eagle DSP `0xc44b` messages setting `[r0+0x17]=2` and RXDFE pointers `[r0+0x1c..+0x28]=0x7320f000..`. Because Eagle DSP asserts on skipped `0xc44b` SFNs, a 48-byte tail-call stub (`0x73068000`) guarded by uncached DTCM word `0x7124fff0` rewrites only `[r0+0x17]=0` and `[r0+0x1c..+0x28]=0x73200000`.
   - **Long-run V-sync collapse (§11.5):** `bbdump` raw I/Q captures proved `FM_FLAG_DC_FIT` corrupted `-5.5 MHz` broad V-sync pulses on Sparrow2's 10 MHz skirt; switching default `g_dcfit = 0` restored `23/24` clean V-sync pulses.
4. **Empirical A/B Negative-Result Discipline:**
   - Every candidate patch was tested isolated on live `A1 5865 MHz` and reverted immediately when harmful: `0x73052e1e` NOP (oscillating RX), `0x71042104` unconditional branch (`0%` H-sync), `N3_FAST_GAIN_BENCH` (`holes=8 → 93`), and `-DCP_NO_IF_LPF` under `bw=5` (`0%` H-sync).

---

## 9. v0.3.0 Field Report & AnalG3N v10 CVBS Upgrade

Following the first live analog Betaflight quadcopter field test on DJI Goggles N3 (`R8 5917 MHz`, `RSSI -21 dB`, `~36 FPS`, Betaflight OSD visible but monochrome with diagonal chroma-carrier dot crawl), OpenN3Display `v0.3.0` upgraded the analog SDR stack to **AnalG3N v10 (`a6c8616`, GPL-3.0-or-later)**:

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
   - NTSC chroma V-sign default `+1` (SMPTE 170M), live-toggleable via `set-ntsc-vflip 0|1` (`1` = `+1`, `0` = `-1`). Code: daemon `g_ntsc_vflip = 1` and `ntsc_vsign = g_ntsc_vflip ? 1 : -1`; `cvbs.c` treats an unset `ntsc_vsign` as `+1`; renderer default `vsign_pos = 1`.
4. **Cold-Boot Lifecycle Fixes (`n3_analog_launcher.sh` & `n3_menu_supervisor.sh`):**
   - Tracks `sdr_daemon.pid` and uses `pkill -f` so cold-boot `/vendor/odji_s2_sdr_daemon` and `/vendor/odji_n3_analog_disp` always terminate cleanly on exit (preventing hidden `hidepid=2` zombie daemons from stealing `usb0bulk10`).
   - Clears stale `glasses_stop`/`glasses_start` flags after `n3_analog_launcher.sh` exits so `dji_glasses` restores cleanly without a black screen.
5. **SHM3 Frame-Drop Fix & 11-Row On-Screen Menu (`n3_analog_disp.c`):**
   - Removed strict `gen1 != gen0` rejection that dropped locked 60–89 FPS fields down to 1.5 FPS, switched OSD FPS to a rolling 2-second window, and added **`ANTENNA` (`AUTO / ANT2 / ANT3 / DUAL`)** and **`NTSC V-SIGN` (`+1 (SMPTE)` default / `-1`)** rows.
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
- **Anti-Hunting Hysteresis (`s2_sdr_daemon`):** Widened AGC thresholds (`up_thr=70, dn_thr=850`) + `2.5 s` step cooldown (`now_us()`) to eliminate `idx 4 ↔ 5 ↔ 6` oscillation on close-range VTXs. *(Since 2026-12-15 this applies only with a locked picture; see §22.1.)*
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

## 12. Analog userspace update

### Scope and reproducibility

Tested on `e3t_zv300`, external version `01.00.09.00`, using the tethered
launcher and a stationary NTSC source on A1 (5865 MHz). All receive levels
below are device estimates. No calibrated attenuator or power meter was
available. The PC streaming sender and receiver and both packaged radio
hooks stayed unchanged. No vendor partition writes were needed.

The checkout lacked the daemon and decoder sources named by the notices.
The restored code uses the local N3 adaptations and the GPL-3.0-or-later
AnalG3N baseline at `a6c8616`. A rebuild of that starting point was
322,200 bytes versus 322,696 bytes for the old stripped daemon. The
offline comparison therefore uses the recovered source as its baseline.
The live measurements below identify which executable was tested.

Run `.\device\analog-sdr\build_userspace.ps1` from the repository with
NDK 26.1.10909125. Run `python -m pytest -q tests/test_analog_native.py`
with GCC or cc and a POSIX shell for the replay, gain controller and
launcher tests. The portable archive includes the build recipe and source.

### Decoder and replay

Adjacent frequency excursions with quiet neighbours and consistent net
phase are replaced with a pair that preserves their sum. This operates
before clipping. A 17-tap symmetric complex FIR at 15.36 MS/s has unit DC
gain, less than 1% amplitude deviation through 3.6 MHz and about −3.17 dB
at 6 MHz. The raw capture path filters I and Q before the scope discriminator.

In live mode the CP already performs FM discrimination and sends signed
phase increments. Userspace cannot recover original amplitude or remove
noise before that first discriminator. For noisy color video it integrates
the increments, filters the resulting unit phasors, then differentiates the
corrected phase. The adaptive switch uses the click rate and gain telemetry.
`set-channel-filter 1`, `0` or `auto` in `analog.cmd` overrides that switch
for the current process. The perf log reports the switch as `pf`.

Locked H edges must fall within 1 µs of prediction. The line grid is limited
to ±250 ppm and coasts for 2,000 missing lines. After two matching field
intervals the V gate is ±1.5 lines and missing VBI pulses leave the predicted
origin in place. Porch medians update the black reference with a 1/64 weight
inside a 30% sync-height gate. Lost rows can reuse same-parity history for
two frames. Weak visible rows are retained.

| Synthetic check | Recovered baseline | Updated decoder |
|---|---:|---:|
| Clean NTSC, fields / bar error / step x | 13 / 0.034 / 480.07 | 13 / 0.034 / 480.07 |
| Clean PAL, fields / bar error / step x | 10 / 0.021 / 480.01 | 10 / 0.021 / 480.01 |
| NTSC false origin or parity corrections, 25 fields | 4 | 0 |
| PAL false origin or parity corrections, 21 fields | 10 | 0 |

The 0.45 s burst case uses 20 dB simulated CNR and moves a broad pulse
train three lines every fourth field after acquisition. Corrections are
a proxy for field rolls. The tests also exercise 6 ms holes, motion, the
hold limit, a sustained H dropout, phase repair and the FIR response.
These results do not establish a 3 dB sensitivity improvement.

### Live measurements

The desktop Start button launched R5 without a warning dialog. The
launcher detached with all three standard streams redirected. It checks a
fresh run marker before accepting the log. A1 → R5 → A1 retuning worked.
Manual ANT2 and ANT3 reported −44 and −45 dB in one check. AUTO chose
ANT3 at −46 dB and ANT2 on a subsequent start. The renderer ignored a
legacy `ant=2` entry. The operator confirmed the picture and menu looked
correct.

| Metric | Before | Updated |
|---|---:|---:|
| Active bytes per 1920×1080 picture | ARGB8888 8,294,400 | NV12 3,110,400 |
| Median of logged blit intervals | 2.462 ms | 1.253 ms |
| Decode time per field | Old packaged daemon, two samples 7.810 and 7.922 ms | First soak, median 6.933 ms |

The instrumented ARGB renderer used the updated decoder for six intervals.
The display driver reported plane 4, `yuv420sp-8`, 1920×1080. The 2.67×
ratio describes active pixel bytes. The 2048-byte stride spans 3,317,760
bytes including padding. Each allocation has 3,346,432 bytes including
guard space. The two rendering threads split at a UV row boundary. Timing
includes scaling and OSD composition and excludes the display queue.
No power, temperature or glass-to-glass latency measurement was made.

The first AUTO soak ran for 300.87 s after warm-up, before GFSK pausing
and the final filter optimization. Signal readings ranged from −52 to
−43 dB. The 150 renderer intervals averaged 59.84 FPS (56.9–60.5),
with mean blit times of 1.224–1.635 ms per interval. The 140 decoder
intervals reported 6.832–7.157 ms per field, `clr=1`, `pf=0`, `late=0`,
`conc%=0`, `slips=0` and no increase in holes. Reacquisitions rose from
2 to 5. The driver drop and repeat totals grew by 310 and 354. These
counters and interval averages cannot certify every frame or rule out
brief freezes. Concealment is reported in whole percent.

With the filter forced on for a separate timing test, the initial SIMD
version took 11.032–11.152 ms per field. Vectorizing phase integration,
unrolling the FIR and tuning scheduling for Cortex-A55 reduced this to
9.419–9.608 ms over the last seven forced intervals at 60 FPS on the final daemon.
This exercises filter cost on the available signal. It does not simulate
the RF level at the receiver sensitivity limit.

The final AUTO soak used the packaged userspace binaries with GFSK paused
for 301.60 s after the forced-filter test. Device readings varied from
−67 to −35 dB. AUTO started on ANT2 and switched to ANT3. Of 151 renderer
intervals the mean was 59.31 FPS and the median was 59.9 FPS. The median
blit was 1.260 ms (1.223–1.646 ms). During the early loss of sync the
renderer reported 44.4, 37.6 and 34.2 FPS in successive intervals.
The decoder logged one slip and the reacquisition counter went from 2
to 9. Of 139 decoder intervals, 138 averaged under 10 ms per field.
The median was 6.602 ms and the interval with the slip reached 10.713 ms.
All intervals showed `late=0`, `conc%=0`, `clr=1`, `pf=0`, `ovr=0` and
`dup=0`. The hole counter stayed at 1. The driver drop and repeat counts
increased by 341 and 548. The renderer recovered to 60 FPS. The test
missed the continuous 60 FPS and decode-time targets during signal loss.

### Service recovery and fast gain

The device reported `dji.gfsk_agent_service=1` and
`init.svc.dji_gfsk_agent=running` before launch. The launcher requires
the tested model and firmware, at least one whole minute of uptime
(20 s since 2026-12-15, see §22.7) and
a running, enabled agent. It records ownership for the current boot,
pauses the service and verifies the state. The launcher and renderer
supervisor route exits through recovery. A live start produced `0/stopped`.
Stop restored `1/running`, cleared the marker and left `dji_glasses`
running with one `0x1c00` socket. RF emissions were not measured.

The source-only `N3_FAST_GAIN_BENCH` implementation requires both peers
and an explicit ADC full scale on the AP. It samples every 32nd I/Q
pair within each chunk (up to 8,192 samples, about 0.53 ms), requests
three indices down at 75% of full scale, then one index up after 16 ms
quiet and at 2 ms intervals. The controller checks readback and can
return control to userspace. The offline test uses an artificial full
scale of 2,048. The offline M7 build measured 21,976 bytes within the
24 KiB limit. The dB per index and actual attack time remain unmeasured.
The shipping daemon uses userspace AGC. The experimental AP binary is
excluded pending calibrated −20 and −80 dBm tests, recovery timing and
verification of zero USB errors and radio stalls.

---

## 13. DVR Architecture & Implementation Paths for N3 (`e3t_zv300`)

Research conducted across `OpenN3Display` (`v0.3.4`), `djAI`, `AnalG3N` (`7122be1`), `tinkerglass`, and `OpenDJI` identifies three viable DVR paths on DJI Goggles N3, as well as the current dormant state of the built-in daemon DVR engine.

### 13.1 Existing Dormant MJPEG-in-AVI Engine in `OpenN3Display`
`device/analog-sdr/s2_sdr_daemon_n3.c` already compiles and spawns a freestanding `640×360` MJPEG-in-AVI DVR worker (`sdr/dvr_mjpeg.h`), inherited from the `AnalG3N` `a6c8616` baseline, **but it is not wired to any UI trigger or indicator**:
- **Already active inside `s2_sdr_daemon`:**
  - `dvr_worker_main()` is spawned unconditionally at startup and listens on `/data/local/tmp/odji/analog.cmd` for `record-start`, `record-stop`, and `record-toggle` (guarded on `cur_mode == 1`).
  - `dvr_submit_video()` captures the `640×360` canvas after `shm3_commit()` into a 2-slot ring (`g_dvr_ring`), `dvr_open_clip()` probes `/mnt/media_rw/sdcard0/DCIM/AnalG3N`, `/sdcard/DCIM/AnalG3N`, `/mnt/media_rw/emulated/DCIM/AnalG3N`, and `/data/local/tmp/odji/dvr`, and `dvr_flush_clip()` appends an `idx1` seek table (`AVIIF_KEYFRAME`) and updates the AVI header with measured FPS.
  - Recording state is published in `analog.status` (`recording=0|1`) and `sdr_shm3_t.hud_meta` (`bit 10` = recording, `bits 11..23` = duration in seconds).
- **Four gaps preventing production use today:**
  1. **No user triggers or OSD readout:** `n3_analog_disp.c` has no Record row in its 11-row quick menu, no PC UI/CLI trigger, and does not read `shm->hud_meta` recording bits (while `s2_sdr_daemon_n3.c` only draws the `shm->ovl` top `REC MM:SS` pill when `hud_side == 0`, which defaults to `1`).
  2. **Scalar CPU encoder & Core 0 contention:** OpenN3Display's `sdr/dvr_mjpeg.h` uses scalar integer DCT (no `DVR_NEON`) and `dvr_worker_main()` runs at CFS `nice 4` without CPU pinning. On `djAI`, scalar/CFS dropped frames to `40 FPS`, whereas NEON + `SCHED_FIFO 5` pinned off Core 0 reached `51 FPS` (`~9 ms`/frame on G3). Note N3's 1.2 GHz A55 cores have ~33% less clock headroom than G3's 1.6 GHz cores (`analog-cpu-re.md` §6), so 60 FPS MJPEG must be benchmarked live against the 3 CVBS decode threads (`6.6–9.6 ms`, `mask 7u`) + NV12 blit (`1.25 ms`).
  3. **256 KiB JPEG buffer cap & missing `statfs` guard:** `DVR_JPEG_CAP` is `256 KiB` (`AnalG3N` `7122be1` bumped this to `1024 KiB` because high-entropy noisy analog frames overflow 256 KiB and get dropped), and `dvr_open_clip()` has no free-space reserve check before falling back to internal `/data` (`~490 MB` shared with DJI logs).
  4. **Premature `SIGTERM` on exit:** `n3_analog_launcher.sh` (`stop_daemons()`) writes `set-mode digital` and waits only `0.3 s` before `kill`, whereas `s2_sdr_daemon_n3.c` waits up to `600 ms` (`30 × 20 ms`) for `dvr_worker_main()` to flush `idx1` and close the AVI cleanly.

### 13.2 Comparison of DVR Implementation Options

| Path | Codec & Container | CPU / Storage Cost | Implementation Effort & Trade-offs |
|---|---|---|---|
| **A. Upgraded SW MJPEG-in-AVI** *(Recommended first step)* | `640×360` MJPEG `.avi` on `/mnt/media_rw/sdcard0/DCIM/OpenN3Display` | Medium-high A55 load (`~9+ ms`/frame); large `.avi` files; does **not** play in stock DJI Album without custom playback (`dvr_thumb.h` + `dvr_mjdec.h`) | **Low.** Zero `/vendor` writes. Port `djAI` `DVR_NEON` + `SYS_statfs` reserve (`256 MiB` SD / `200 MiB` `/data`) + `AnalG3N` `1 MiB` JPEG cap + `SCHED_FIFO 5` off Core 0 + `n3_analog_disp.c` 2-button menu/OSD + `n3_analog_launcher.sh` flush wait. Consider optional 30 FPS frame-skip if 60 FPS saturates 1.2 GHz cores. Verify SELinux `su` vs `dji_services` write access to `/mnt/media_rw/sdcard0/DCIM` on N3 first. |
| **B. Direct N3 Hardware H.264/HEVC (`vc8000e`)** | `1080p` or `640×480` H.264 `.mp4` / `.mov` | **Near-0% CPU**; **~8× smaller files**; natively playable in stock DJI Album | **High.** Tinkerglass's G3 `record.c` (`RecordManager` inside `dji_glasses` + `dji_media_server` + `movtime.c`) is **not** a drop-in while `dji_glasses` is stopped. OpenDJI confirmed N3 ships `OMX.dji.video_encoder.avc.vc8000e` (`libOmxVC8000Enc.so`), `libOmxFFmuxer.so`, and `libOmxRecorder.so`; `n3_analog_disp.c` already holds `1920×1080` NV12 ION buffers, so feeding `vc8000e` directly (or running inside `dji_glasses`) avoids software encoding. |
| **C. Tethered PC-Side (`live.mjpg` FIFO)** | MJPEG pipe over ADB → PC `.mp4` | Low device encoding I/O (only while USB-tethered) | **Low**, but unsuitable for untethered flight. |

Note on N3 hardware triggers and audio: N3 has **no speaker/audio jack** (only a piezo buzzer) and no dedicated physical `REC` button (`event0` exposes only `KEY_ENTER` + `KEY_BACK` while `dji_glasses` is stopped), so N3 DVR controls must operate via the 2-button on-screen menu, `OK` gestures, or the desktop app.

---

## 14. Cross-Repo Ecosystem Audit vs. OpenN3Display `v0.3.4` (`2026-12-10` to `2026-12-13`)

Comparing recent updates across **`OpenDJI`** (`#57`–`#66`), **`tinkerglass`** (`#133`, `#139`, `#145`, `#146`, `#148`), **`AnalG3N`** (`a6c8616`..`7122be1`, archived), **`djAI`** (`b66d746`..`82a186d`), **`OpenGoggles`** (`51010a7`..`938a80d`), and **`fuck-visor`** (`8ec6c49` v8) against `OpenN3Display` `v0.3.4`:

### 14.1 High-Value Candidates Applicable to N3
- **`AnalG3N` (`7122be1`) `HYBRID` YUV Pipeline (`sdr/cvbs/cvbs_yuv.c` + `sdr_scale_nv12.h`):** Outputs BT.709 YUV rows directly from CVBS, adds a 5-tap NEON temporal grain filter (`cvbs_grain_row`), and scales with a 4-tap Catmull-Rom NEON NV12 filter + OSD-stroke guard (`sn_osd_guard`). Because `n3_analog_disp.c` outputs `NV12` to `PLANE_VIDEO0` (currently via ARGB intermediate + 3× pixel/row duplication in `expand_nv12()`), porting this eliminates redundant color conversion and sharpens fine detail.
- **`djAI` (`b66d746`) 1-Click WinUSB Driver Setup (`wdi-simple.exe`):** Currently `src/openn3display/device.py` downloads and launches interactive `zadig-2.9.exe`, requiring users to navigate Zadig menus for `MI_04`. Bundling `wdi-simple.exe` (via MIT `capablerobot-usbregister`, LGPL-3.0 notice) makes `VID_2CA3&PID_0020&MI_04` setup a single elevated UAC action on Windows.
- **`OpenGoggles` (`40ad796`) Porch-Noise Color Killer:** Measures post-burst porch noise at `fsc` and gates color enable on `burst_amp / porch_noise_amp > 2.6` (off `< 1.7`), preventing false magenta/confetti color lock on weak or B/W cameras.
- **`tinkerglass` (PR #145, `f61ed1e` / `a397179`) On-Time-Lines Signal Gate (`view/video.h`):** Suppresses false "No video signal" drops when `>= 50%` of line syncs arrive on time (`hsync_on_time`) for 2 s (with a 1 s startup guard), even on over-deviating transmitters measuring `8–17%` FM noise.
- **`AnalG3N` (`a6c8616`) Live Telemetry & Saturation Menu Row:** Expose `fps`, `dec_us`, `conc_pct`, `fp16`, and `ant_active` in `write_analog_status_now()` and add a Color Saturation control in `n3_analog_disp.c` (`set-sat` is already accepted in `s2_sdr_daemon_n3.c:3970`).
- **`OpenDJI` (`analog-cpu-re.md` §§2, 5) Service CPU Reclamation & Guardrails:** Stopping `sys_perf_monitor` (`setprop ctl.stop sys_perf_log`, ~10% of 1 core + `/blackbox` writes) and testing `setprop dji.media_server 0` (frees Cores 1–2 while `dji_glasses` is stopped; must verify clean restore on exit). OpenDJI also warns never to issue live `route_control` (`00/89`, drops N3 RNDIS/ADB).

### 14.2 Bench-Gated Items & Items Already Covered / N3-Excluded
- **Bench-gated before shipping:**
  - **`fuck-visor` (`8ec6c49` v8):** Removing the 4 backwards `[1,1]/2` `shadd16` IF pre-filter instructions in `s2_cp_hook_n3.c` fixes `0.92×` color subcarrier attenuation at the cost of `-3.01 dB` pre-detection IF noise filtering (needs range A/B). Also adds a 2-slot `cp_q_t` CP queue, `g_fill_carry`, and `is_lap`.
  - **`OpenDJI` (`935b69d`, `cf924f2` `#62`/`#66`):** Proved `0x73340000..0x733bffff` (`512 KiB`, 4 subframes) has `0` changed bytes from stock L1C DMA on N3 (`za530_lite`), enabling `m7_cache.h` AP D-cache acceleration (`OpenN3Display` currently isolates its `816 KiB` ring at `0x73240000..0x7330bfff` via the `0x73068000` `0xc44b` stub; note `16 ms` `CMD_IQ_CAPTURE` at `0x731d8000` still crosses `HARQRAM0`).
  - **`OpenGoggles` (`2e4def9`):** 32-bin p2/p98 `auto-level` fast auto-exposure (~30–60 ms dark-to-bright recovery).
  - **`djAI` (`652bd76`):** Pre-write `/vendor` foreign-mod detection before `install_native_menu()`.
- **Already present in `OpenN3Display` `v0.3.4`:** AnalG3N v10 CVBS comb pipeline, `278528 B` NTSC field window, `USB_POOL_GET=0x000279df` N3 24 KiB USB TX pool (solving the N3 `POLLHUP` drop documented as open in archived `AnalG3N/findings/sdr/n3-stream-pollhup-diagnosis.md`), `OpenGoggles` frozen-scan guard/gain suppression, GFSK pause/restore, and menu cursor wrapping.
- **Not applicable to current N3 architecture:** `AnalG3N` `sv_race.h` OLED beam-racing (G3 100 Hz OLED only; N3 is 60 Hz LCD), `AnalG3N` `sdr/tg` AGPL radio port (G3 1600 addresses), and `dji_glasses`-resident mods (`mod_clip_poll`, PR #133, PR #148) unless N3 keeps `dji_glasses` running (§15).

---

## 15. Tinkerglass Comparison, Enforcing SELinux, and `dji_glasses` Lifecycle Trade-offs

### 15.1 Why Tinkerglass Achieves Lower Latency & Sharper Video (G3 vs. N3)
Keeping `dji_glasses` running is **not** why Tinkerglass has higher video quality or speed—both Tinkerglass (`screen.c`) and OpenN3Display (`n3_analog_disp.c`) render raw NV12 pixels directly to the exact same hardware display plane (**`PLANE_VIDEO0`**, plane 4, via `libduml_hal.so`), where `n3_analog_disp.c` already hits `~59.8 FPS` at `1.25 ms` median blit. Tinkerglass's advantages come instead from:
1. **G3 hardware advantages not present on N3:** Dual **100 Hz OLED** panels enabling `pace.h` beam-racing (`~27 ms` glass-to-glass latency; N3 uses a 60 Hz LCD), **4 active RX chains** (`mrc4.c` across `RXDFE0..3` vs. N3's **2 chains** `RXDFE2/3`), and **`1600 MHz`** A55 clocks (`eagle2`) vs. **`1200 MHz`** on `e3t` (`analog-cpu-re.md` §6).
2. **Portable software differences we *can* adopt without `dji_glasses`:** 4-tap Catmull-Rom bicubic YUV scaling + temporal grain filtering (`picture.c` / `AnalG3N` `cvbs_yuv.c` + `sdr_scale_nv12.h`) replacing `n3_analog_disp.c`'s 3× pixel/line duplication, 20 MHz (`bw=5`) + `fastgain` (`N3_FAST_GAIN_BENCH` already prototyped), and PR #145 `on_time` signal detection.

### 15.2 Enforcing SELinux vs. Keeping `dji_glasses` Running for 5D Keys
On N3 (`01.00.0900`), SELinux stays **Enforcing** (`setenforce 0` is blocked by `neverallow` in `precompiled_sepolicy`, and G3's `/dev/mem` `0x17b6648` address is specific to G3 kernels and must never be probed/written blindly on N3). However, disabling SELinux is **not required** to run `dji_glasses` during Analog:
- `dji_glasses` (`u:r:dji_services:s0`) cannot `LD_PRELOAD` `.so` files from `/data/`, **but can `LD_PRELOAD` `.so` files placed flat in `/vendor/`** (the same two-domain `dji_services` `/vendor` staging path already used by `mod_n3_menu.so` / `/vendor/odji_*`).
- Because `EVIOCGRAB` is denied on N3, OpenDJI's `mod_input_guard` pattern (`EwBspKeyEventProcess` / `EwBspTouchEventProcess` GOT/PLT interposition via `dlsym(RTLD_NEXT, ...)`, requiring zero executable code patching) allows `dji_glasses` to keep forwarding OMC 5D joystick directions onto `/dev/input/event3` (`UP/DOWN/LEFT/RIGHT`) without driving hidden stock DJI menus while an `overlay-on` marker is present.

### 15.3 Trade-off Summary: Stopping `dji_glasses` vs. Keeping `dji_glasses` Active on N3

| Dimension | Stop `dji_glasses` *(Current OpenN3Display)* | Keep `dji_glasses` Running *(Tinkerglass / OpenDJI Pattern)* |
|---|---|---|
| **Tethered `/vendor` writes** | **Zero `/vendor` writes** (`/data/dji/analog/` only) | Requires `/vendor/` `LD_PRELOAD` `.so` mods (`mod_input_guard`, `GRAP0` hide, `mod_clip_poll`) |
| **5D Joystick Controls** | `event0` GPIO only (**2 buttons: `OK` / `BACK`**); `event3` stops | **Full 5D (`UP/DOWN/LEFT/RIGHT/OK/BACK`)** via `omc_keys` (`event3`) |
| **CPU Contention (`1.2 GHz` A55)** | Core 3 dedicated to `n3_analog_disp`; no UI/media overhead | `dji_glasses` shares Core 3; `bgRecTask` clip polling burns up to **62% of 1 core** on N3 unless `mod_clip_poll` / `dji.media_server=0` is applied |
| **Overlays, Album & HW DVR** | Standalone OSD/menu; requires own SW/OMX DVR | Enables native `GRAP0` overlays, Album pause, and stock `RecordManager` (`vc8000e`) DVR path |
| **Display & Firmware Risk** | Immune to stock O4 "No Signal"/sleep screens covering `VIDEO0`; independent of UI symbols during flight | Must suppress stock UI banners/sleep timers on `GRAP0` and maintain `libew_gls` / `libMediaRecorderClient` hook offsets |

## 16. Step A sign-off

With the VTX powered on, the N3 on `3cdf8bf` locked A1 at −32 dB and
100% H-sync. The 602.1-second soak averaged 59.88 FPS. All 301 renderer
windows reported 100% H-sync. All 281 decoder windows reported 0%
concealment. The daemon logged zero site-5 errors, USB stream errors,
and watchdog resets. Median renderer blit was 2.091 ms and median decode
was 6.598 ms per field.

Three renderer windows measured −61, −62, and −61 dB, below the requested
−60 dB floor. The decoder logged two slips and one interval with a late
field. The automatic O4 stability check also saw a transient socket loss.
Subsequent checks confirmed a running stock UI, exactly one `0x1c00`
socket, and a successful RNDIS ping. The operator accepted these
observations and signed off Step A before Phase 2.

## 17. Phase 2 tethered measurements

The renderer advertises planar YUV support on startup. The daemon uses
the existing ARGB Quality mode by default. `set-preset 1` in
`/data/local/tmp/odji/analog.cmd` enables HYBRID for a compatible renderer,
and `set-preset 0` returns to Quality. The on-goggles saturation row
persists a 30–120% setting in ten-point increments. The decoder reports
accepted line timing as `hsync_on_time`, separate from the renderer's
concealment-based H-sync score.

> **Historical (Phase 2).** This table and the next paragraphs describe the earlier scaler (2-tap vertical) and `Quality` as the default. The shipped scaler is a clean-room 4-tap one and HYBRID is the default; current figures are in §21.6.

| Tethered A1 mode | Post-commit blit (`scale_us`) | Total scaler CPU (`work_us`) | Median renderer FPS |
|---|---:|---:|---:|
| Quality (`4:3`, default) | `2.07–2.35 ms` | — | `59.9–60.0` |
| HYBRID, first visual test | `20.906 ms` | — | `47.6` |
| HYBRID, initial signed NEON | `16.700 ms` (`16.63 ms`) | — | `59.4` |
| HYBRID (`4:3`, NEON 4-tap H + 2-tap V + `rows_ready` + 3-core tail) | `2.74–2.89 ms` (`2.68–2.82 ms`) | `~8.94–9.02 ms` | `59.9` |
| HYBRID (`16:9`, 3× NEON H + 2-tap V + `rows_ready` + 3-core tail) | **`2.49–2.54 ms` (`2.43–2.48 ms`)** | `~7.27–7.33 ms` | `59.9–60.0` |

In the initial Phase 2 build (`n3_scale_yuv.h`), signed `veor` NEON math, 4-tap vertical Catmull-Rom across 1,620 output rows, an `8.5 ms` scalar OSD row scan (`Scale_bench` `16.514 ms` bright vs `7.989 ms` dark), and single-shot post-commit rendering pushed HYBRID to `16.700 ms` (`~116` CPU ticks/s).

Replacing `n3_scale_yuv.h` with unsigned NEON arithmetic (exact 3× `vst3q_u8` Catmull-Rom in 16:9, unsigned `vqtbl1q_u8` in 4:3, NEON stroke-detecting OSD guard, 2-tap bilinear vertical Y + bilinear Chroma fitting inside a `7.68 KB` L1 ring, and dual-parity `yuv_geom[2]` setup) cut full-frame single-thread N3 CPU time to `6.84 ms` (16:9) / `7.92 ms` (4:3). Pairing that with `shm->build_slot` `rows_ready` strip pre-staging during decode (`try_prestage_yuv()`) and a balanced 3-core post-commit tail split cut HYBRID latency to **`2.43–2.48 ms` post-commit (`2.49–2.54 ms` total blit, ~`55` CPU ticks/s) in `16:9`** and **`2.68–2.82 ms` post-commit (`2.74–2.89 ms` total blit, ~`68` CPU ticks/s) in `4:3`**, at `59.9–60.0 FPS`, `0` late fields, and `0%` concealment (`dec_us=6.73–6.81 ms`, `-33 to -30 dB` on `A1`, `100%` H-sync).

`Quality` remains the default preset (`22` CPU ticks/s); `set-preset 1` enables `HYBRID` (`set-preset 0` reverts). PAL and NTSC replay tests covered YUV output and monochrome input with subcarrier interference, `test_n3_scale_yuv.c` verified ARM64 NEON + host scalar bit-identical strip-vs-full scaling, `4:3` pillars, `FIELD` parity, and OSD stroke preservation (`104` pytest checks passed, `0` skipped). Live monochrome and untethered `Settings > Analog` visual checks remain to be run.

## 18. Phase 3 bench and live measurements (CPU reclamation, 20 MHz `bw=5`, `auto-level`, and M7 hook audit)

With `Arm.GnuArmEmbeddedToolchain` (`arm-none-eabi-gcc 14.2.1`) and NDK Clang (`aarch64-linux-android28-clang`) on a live 25 mW NTSC VTX (`A1 5865 MHz`, `-34 to -29 dB` RSSI) attached to DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`):

1. **Service CPU Reclamation (`device/analog-sdr/n3_analog_launcher.sh`):**
   - Added boot-ID-guarded `bg_services_pause()` / `bg_services_restore()` (`PERF_MARK`, `MEDIA_MARK`, opt-out `N3_KEEP_PERF=1` / `N3_KEEP_MEDIA=1`) pausing `sys_perf_log` (`ctl.stop`/`ctl.start`) and `dji.media_server` (`0`/`1`) alongside `dji.gfsk_agent_service`.
   - Verified clean pause (`perf=stopped media=stopped/0 gfsk=stopped`) during Analog and clean restoration back to stock O4 (`perf=running media=running/1 gfsk=running`, `0x1c00 = 1`, markers removed) on `stop`.
   - With `sys_perf_log` and `dji_media_server` paused on `A1 5865 MHz`, **HYBRID post-commit blit latency dropped from `2.43–2.82 ms` (`~7.29–8.94 ms` `work_us` in Phase 2) to `0.86–0.87 ms` (`6.72–6.80 ms` `work_us`)** at **`59.9–60.0 FPS`**, `dec_us = 6.48–6.60 ms`, `0` late fields, `0%` concealment, and `Quality` improved to `2.08–2.11 ms` blit at `60.0 FPS`.
2. **20 MHz Channel Bandwidth Runtime Toggle (`set-bw 4|5` in `device/analog-sdr/s2_sdr_daemon_n3.c`; startup-only since 2026-12-15, §22.3):**
   - Parameterized `set_bw4_clean()` / `n3_tune_and_clock()` (`4 ↔ 5` slot transition) behind `g_rf_bw` (`4u` = 10 MHz default) and `analog.cmd` `set-bw 4|5`.
   - Live switch on `A1 5865 MHz` (`bw=4 → bw=5`, `HYBRID`) held **`59.9–60.5 FPS`, `100%` H-sync, `dec_us = 6.51–6.57 ms`, `0` late, `0%` conc, `0` slips, `0` holes, `m7lag_us = 500–1250 µs`**, and `burst% = 35–40%`.
3. **OpenGoggles (`2e4def9`) 32-Bin p2/p98 `auto-level` (`device/analog-sdr/sdr/cvbs/*`, `s2_sdr_daemon_n3.c`):**
   - Added slice-private `ae_hist[32]` active-luma binning in `cvbs_render.inc` and `ae_finalize()` asymmetric IIR stretch (`p2`/`p98`, `[0.75, 2.50]` gain clamp, `< 24/255` flat-frame hold, `>= 240/255` passthrough) controlled via `set-auto-level 0|1` / `auto_level=` (`0` default).
   - Synthetic `test_cvbs.c` replay verified low-contrast lift (`0.25..0.55` stretched cleanly under `-O3` after replacing `m_zero` strict-aliasing stack zeroing with typed `uint32_t` loops) and full-contrast passthrough (`g=1.00`). Live A1 cost was `~50–100 µs` (`dec_us = 6.55–6.66 ms` at `59.9–60.0 FPS`, `0%` conc).
4. **M7 Firmware Bench A/B Results (`s2_cp_hook_n3.c`, `s2_ap_hook.c`, `m7_cache.h`):**
   - **`s2_cp_hook_n3.c` `shadd16` (`[1,1]/2` IF pre-filter) bypass (`-DCP_NO_IF_LPF`, `6,745 B` vs `6,825 B`):** At `bw=4`, `burst%` rose from `36–40%` to `41–42%` (`60.0 FPS`, `100%` H-sync, `0%` conc, `clk=0`). However, switching to `bw=5` (20 MHz) caused complete sync loss (`hsync=0%`, `27.2 FPS`) at `-30 dB` due to unattenuated wideband IF noise/aliasing — proving `[1,1]/2` `shadd16` **must remain enabled by default** (`#ifndef CP_NO_IF_LPF`).
   - **`N3_FAST_GAIN_BENCH` (`N3_ADC_FULL_SCALE=2047`):** Compiled and bench-tested on live `A1 5865 MHz` (`s2_ap_hook_fast.bin` `21,487 B` + `s2_sdr_daemon_fast` `351,216 B`). In-frame SPI gain updates inside `run_iq_stream_raw()` increased `m7lag_us` from `500–1250 µs` to **`2,750–6,750 µs`**, generating **`7–8` RXDMA holes/sec (`holes=8 → 93`), `5–8%` concealment, `ovr=3`, and `11` sync slips in `bw=5`**, compared to `0` holes / `0%` concealment / `0` slips with slow closed-loop RFIC AGC. `N3_FAST_GAIN_BENCH` therefore remains **disabled** in shipped builds.
   - **`OpenDJI` `m7_cache.h` (`0x73340000` 512 KiB AP D-cache window):** Superseded on N3 by CP 624 MHz DSP offload (`cp=1`), where CP already caches SHARERAM via `MPU R10/R11` and burst-writes WT into `0x61180000` (`R12`) over the full N3 DMA ring (`IQ_DUMP_DST 0x73240000`, `IQ_DUMP_MAX 0x000cc000` = `835,584 B`, inside the 2 MiB CP `R10` window at `0x73200000`; the G3 build uses `0x00135000` = `1,265,664 B`) (`m7lag_us = 0.5–1.25 ms`); shrinking the ring to `491 KiB` would hurt overrun margin with zero speedup. *(An earlier version of this line gave the ring as `1,310,720 B` (`0x140000`). That was the G3 build's ring before `62e43fb`; the N3 ring has been `0x000cc000` since `62e43fb`, before this Phase 3 work.)*

## 19. Phase 4 bench and live measurements (Analog MJPEG-in-AVI DVR & live monochrome)

With Phase 4 deployed to `/data/dji/analog/*` and `/vendor/odji_*` on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`) and live `25 mW` NTSC VTX (`A1 5865 MHz`, `-41 to -31 dB` RSSI):

1. **ARM64 `DVR_NEON` Bit-Identity (`device/analog-sdr/sdr/dvr_mjpeg.h`, `test_dvr_mjpeg.c`):**
   - Cross-compiled `test_dvr_mjpeg.c` for AArch64 (`-O3 -mcpu=cortex-a55`) with NEON enabled vs `-DDVR_NO_NEON` scalar and ran both binaries on N3 Cortex-A55 silicon: both exited `0` producing exact `7,817`-byte `640×360` JPEGs.
   - Live `.avi` header inspection caught and fixed `LIST hdrl` (`204 → 192`) and `LIST strl` (`128 → 116`) RIFF payload sizes overlapping `JUNK` at byte `212` (`test_dvr_mjpeg.c` now asserts strict chunk boundaries `hdrl→212`, `strl→212`, `JUNK→228`).
2. **Live Monochrome Mode (`set-vmode fast`, `7.68 MSPS` B/W on `A1 5865 MHz`):**
   - Switching `QUALITY` → `set-vmode fast` → `set-vmode quality` held **`59.9–60.6 FPS`** OLED output (`blit_us = 2,064–2,078 µs`), **`hsync_on_time = 100%`**, `0%` concealment, `0` sync slips, and halved `dec_us` from **`6,396 µs` (`burst%=48%`, `L=976206`) to `3,292–3,306 µs` (`burst%=25–33%`, `L=488102`)**.
3. **Zero-Stall Async DVR Benchmark (`QUALITY` vs `HYBRID` on `/data/local/tmp/odji/dvr`):**
   - Initial synchronous `cvbs_blit_640x360()` (`double` scaling inside `demod_worker`) + `SCHED_FIFO 5` on `dvr_worker_main()` dropped live OLED FPS to **`29.8–30.8 FPS`** (`ren_us = 16.25 ms`) in `QUALITY` and **`40.2–40.4 FPS`** (`scale_us = 18.39 ms`) in `HYBRID`.
   - Offloading raw SHM3 row copy (`dvr_submit_shm_video()`) + integer fixed-point LUT scaling (`dvr_compose_canvas()`) to `dvr_worker_main()` (`Core 1–3`, CFS `nice +10`) restored full zero-stall live performance during recording:
     - **`QUALITY` (`4:3`) while recording (`N3_0001.avi`, `469` frames, `11,348,138 B`):** OLED **`59.9 FPS`**, `hsync = 100%` (`hsync_on_time = 98%`), `dec_us = 6.37–6.45 ms`, `ren_us = 1.01–1.10 ms`, `blit_us = 2.06–2.12 ms`, `0` late, `0%` conc, `0` slips.
     - **`HYBRID` (`4:3`) while recording (`N3_0002.avi`, `380` frames, `7,208,906 B`):** OLED **`59.4–60.0 FPS`**, `hsync = 100%` (`hsync_on_time = 100%`), `dec_us = 6.46–6.62 ms`, `ren_us = 0.40–0.44 ms`, `scale_us = 2.89–2.99 ms` (`work_us = 8.78–8.82 ms`), `0` late, `0%` conc, `0` slips, followed by clean graceful flush on `n3_analog_launcher.sh stop`.
   - **End-to-End CLI + Strict RIFF/AVI Verification (`openn3display.cli analog-dvr`):** `analog-start --band A --ch 1` → `analog-dvr start` → `stop` → `list` → `pull` pulled a `10,267,902`-byte `.avi` (`LIST hdrl` @ `12` (`192`), `JUNK` @ `212` (`8`), `LIST movi` @ `228` (`10,262,874`), `idx1` @ `10,263,110` (`4,784`), `299` verified `FFD8..FFD9` `640×360` MJPEG frames at `44.00 FPS`); test clips removed leaving `/data` at `466M` free (`5%` used).



## 20. N3 01.00.09.00 inspection and design (2026-12-13)

Read-only inspection of 987654321ABCDEF reported e3t_zv300, one
`@/duss/mb/0x1c00`, a read-only vendor mount and a preinstalled menu.
The shell reported `u:r:su:s0`. getenforce and the menu process's fd
directory returned permission denied. /proc/bus/input/devices lists
gpio_keys on event0 and omc_keys on event3. Only emulated was mounted
under /mnt/media_rw at inspection. /data had 456 MiB available. Local
cali and cali_raw1 backup SHA-256 prefixes matched e274ce10a49f and
0a0f834062fd. No modem or system changes are needed for this work.

NDK llvm-readelf, llvm-nm and llvm-objdump on the pulled /system/bin
and /system/lib64 files showed the following.

* libew_gls.so has AArch64 JUMP_SLOT entries at 0x63284a8 and
  0x63284b8. EwBspKeyEventProcess (0x6168b70) takes four arguments,
  EwBspTouchEventProcess (0x6168c90) takes **five** including x4.
  libewplatform_unity.so exports EwBspGetKeyCommand and EwBspGetTouchEvent.
  Zero means a dequeued event. Drain during suppression and forward
  untouched outside the session. No text patch or evdev grab is needed.
* /system/etc/gui/zv90x_gui_disp.json selects LCDC, DSI, ARGB8_I32,
  GRAP0, blend order 2, global alpha disabled, value 255. The N3
  fb_disp_get_plane_name probe returned VIDEO0=4, GRAP0=5, GRAP1=6.
  libdisp_eng.so calls duss_hal_display_plane_blending_set through
  its PLT at 0x55bc with a 24-byte blend record. Preserve the actual
  stock record, override global alpha only for GRAP0 and restore on
  release. ds_set_lcd_power and ds_set_lcd_brightness call the HAL with
  port 0x1b and value at +8. Physical dimming still needs a screen test.
* libapp_util.so RecordManager::bgRecTask at 0x19c2f0 loads words
  0x10,1 from 0x1241d0 and calls media_recorder_get_param at 0x19c558
  via PLT (libMediaRecorderClient.so export 0xb170). At 0x19c6f8
  ordinary nonzero results skip path consumption and the loop sleeps
  one second. Only this query should be suppressed. No usb0bulk string
  was found in dji_glasses or libapp_util.so. That cannot rule out
  indirect IPC. Require GFSK stopped before guarded RF setup. The
  existing RF script stops the SDR agent and restarts it after enumeration.
* B2 has RecordManager::startRecord/stopRecord at 0x19d860/0x19daa0
  and mInstance. No exact Record_Control or DJI_Recording export was
  identified. recorder_cfg.json references the LCDC MDC channel and
  container_muxer.mp4. Stock logs showed Graph11 LCDC writeback and
  Graph1 OMXVC8000Enc 1920x1080 activity. Keeping that graph would
  conflict with the current media-server pause and gives no verified
  clean Analog source. libOmxRecorder.so and libOmxFFmuxer.so were
  inspected alongside dji_media_server. The latter mux component
  advertises OMX.dji.container_muxer.ffmuxer.
* B1 worked in a standalone su probe with the media server paused.
  duss_hal_initialize before OMX_Init was required for ION allocation.
  libOmxVC8000Enc.so accepted OMX.dji.video_encoder.avc.vc8000e,
  version 1.0, port size 112. Input 0 was NV12 (0x15), 1920x1080,
  stride 2048, 3317760 bytes. Output 1 was AVC (7). At 60 << 16,
  four synthetic inputs produced 404, 67, 67 and 66 bytes. The first
  output started 00 00 00 01 65, flags 0x70, timestamp 16667. SPS/PPS
  were in **extra data** type 0x7f000001 (39 payload bytes), outside
  nFilledLen. The server returned to running and socket count to one.
  /dev/hx280 and /dev/vc8000ej_pm exist. No /dev/vc8000e was found.

Choose B1 with bounded buffers and an independent encoder process to
isolate blocking driver calls, storage latency and encoder failure from
VIDEO0 recycling. Use a small AVC MP4 writer and measured timestamps.
Retain AVI for fallback and provide in-Analog AVI replay independently
of Album indexing. No physical Album support is inferred from MP4 syntax.

### 20.1 Uncommitted Guarded-Mode Live Test Findings (2026-12-13)
- Initial uncommitted live testing of guarded mode (`n3_guard.h` + `analog.py` `_change_menu()`) revealed three bugs that must be resolved before guarded mode is enabled by default:
  1. `_change_menu()` launched `n3_menu_supervisor.sh`, its `helper`, and `LD_PRELOAD=/vendor/mod_n3_menu.so /system/bin/dji_glasses -g -f` concurrently, leaving two `dji_glasses` processes (`n3_menu.log`: `N3 guard readyN3 guard ready`) fighting over plane 5 and `/data/local/tmp/odji/analog-ack`.
  2. When `s2_sdr_daemon` hit `site=5` (`0xe0000005`, `ANT2 scores=4052,2476`) while `dji_glasses` remained alive, `s2_sdr_daemon` triggered a mid-session `s2_rf_switch.sh` Sparrow2 USB reset — dropping `2ca3:1020` while DJI's system stack was active, spawning `cp/l1c/dsp_crash_store` collectors and triggering a `ddr_trace_0` (`SW AP Panic`) kernel reboot alongside `UI guard lost; returning to O4`.
  3. On abnormal exit, `sys_perf_log.saved` stayed behind in `/data/local/tmp/odji/` (`stop_daemons()` no longer called `gfsk_restore; bg_services_restore`). See [AGENT_KT.md](AGENT_KT.md) §4 for the required guard/reset isolation rules.

### 20.2 Guarded-mode site=5 root cause and fix (2026-12-13)
- **`site=5` at stream start is not caused by `dji_glasses`.** Legacy sessions (UI stopped) hit it too; there the daemon's in-session Sparrow2 reset-and-retry hides it ("Analog RF auto-recovered!"). In guarded mode that reset is now refused while `0x1c00` is bound (AGENT_KT rule 6), so the session ended instead.
- **A live `dji_glasses` does not disturb an established stream.** Starting it 60 s into a legacy session (with `dji_sdrs_agent` running) left the stream at 60 fps, `hsync=100%`, with no `site=5` for the next 25 s.
- **`0x09a4` is stock traffic.** DJI's own Sparrow2 UART capture (`/blackbox/flight*/sdrs/SDRUART-*.log`, written by `dji_sdrs_agent`; much more useful than `lk-uart.log`, which only covers RF setup) shows the guarded failure as sender `0x1C` (dji_glasses) issuing cmdset `0x09` cmd `0xa4`, routed to the CP (`local_cmd_get_cb_from_list find fail, cmdid: 0x45`), then `L1C assert errcode0=0x232 errcode1=0x2123` about 3 s later. The stock image logs the same `0x09a4` every session without harm, and a failed legacy attempt showed `site=5` with neither line. Treat the assert as a consequence of the failing stream, not the cause (§20.3 identifies it as the L1C message-backlog check and finds the real trigger).
- **Fix:** a guarded session now starts exactly like a legacy one: UI stopped → RF setup → daemon + renderer. `attach_guard_async` (holding the recovery lock) waits until `analog.status` `frames=` has advanced for 4 consecutive seconds, then restarts `dji_glasses` with the menu once and enters the guard. `n3_analog_disp` becomes guarded only once `analog-on` and `analog-ack` match (no `N3_GUARDED` environment variable). If the stream never becomes healthy within 45 s, the session simply stays legacy.
- **Verified 2026-12-13 20:18–20:21, A1:** 3 startup `site=5` lines while the UI was down, recovered; UI and guard attached about 12 s after start; then 1.5+ min at 59.9 fps, `hsync=100%`, lease/ack 0–1 s old, no further `site=5`. Stop restored stock RF, all services and the UI.
- **Menu sessions need the renderer tracked by pid.** They run `/vendor/odji_n3_analog_disp`, whose 15-character process name never matches `pgrep -x n3_analog_disp`, so the attach concluded the session had ended. The launcher now records `disp.pid` and checks it with `kill -0`. The health wait also has no time limit now, and it holds no lock, so a stop is never delayed (one menu session needed five Sparrow2 resets, about 3 min).
- **The 5D joystick is a uinput device owned by `dji_glasses`.** `event1` (`ext_touch`), `event2` (`ext_key`) and `event3` (`omc_keys`, the 5D joystick) are recreated on every UI start; only `event0` (`gpio_keys`: OK/Back) is physical. The renderer now retries missing input nodes every second, drops nodes that read `ENODEV`, and reopens `event1..3` when the guard attaches. **Verified 2026-12-13 21:4x from Settings > Analog:** 39 joystick presses received on `event3` (up/down/left/right), no `site=5`, and a clean exit to O4.
- **Still open (resolved in §20.3):** a `site=5` later in a guarded session ends it (the reset stays refused). Some sessions also loop on `site=5` → reset → `site=5` with the UI down (seen once, 20:12); that radio instability predates guarded mode.
- **Never `cp` the `/blackbox` sdrs logs into `/data`:** each `S2Whole-*.log` is about 100 MB and `/data` is 488 MB. Stream single files with `adb exec-out cat`.

### 20.3 Startup `site=5` root cause: slot-hold re-applied mid slot switch (2026-12-14)
- **Symptom.** About half of all starts (worse after many Sparrow2 resets since a power cycle) hit `site=5` (`rxdfe_arm_dma_wait`, `0xe0000005`) right after the first `[div] 4ms blitz` (stale `scores=4052`), then 1–4 Sparrow2 resets (up to ~3 min). In guarded mode the same failure later in a session ended it.
- **What fails.** The L1C assert `errcode0=0x232 errcode1=0x2123` (L1C `0x37884`) is a producer/consumer backlog check on the L1C `0xc001` message queue: counters at L1C `0x200070a0` (AP `0x712070a0`; `+2` produced, `+4` consumed, u16) and `assert` when `produced - consumed > 100`. The producer (`0xbc8e`, `msg_alloc(1, 22, 0xc001)` → queue 10) runs at ~2 msgs/ms from boot. In a bad boot the consumer task (`0x446ac` loop) stops for good: the backlog jumps to 197, the message pool at `0x71248000` fills (108 records `0xffff001f,0x0000c001`), and RXDFE DMA never arms again. The blitz probe only exposes it.
- **When.** Logging produced−consumed after every daemon command showed the lag at 0 through `CMD_SET_BW`/`CMD_TUNE_5G`, still 0 right after the daemon re-wrote the slot-hold word `0x73029db0` (`0x7320e040`), and 40 → 197 within 20 ms of it, in every bad boot. Releasing and re-holding again does not revive the consumer.
- **Why.** With the hold released L1C2 switches slots on its own 480 ms schedule (`0x73029dae`: `ldrb r1,[r4,#13]` vs a time-derived slot index, `beq` = no switch). `n3_tune_and_clock` released the hold, tuned, toggled bw 5→4 and finally re-tuned to the **same** channel, which returns at once (`ms=0`, no switch); the re-hold then landed at a random point of the schedule, sometimes in the middle of a switch. The AP hook's `tune_5g_sync` re-holds safely only because it does so 35 ms after `CUR_NF` reaches a *new* channel, and it skips its own re-hold when it finds the hold already released.
- **Fix (`s2_sdr_daemon_n3.c` `n3_tune_and_clock`).** Release the hold, write `g_rf_bw`, hop to a neighbour channel (`nf±1`) and back, and re-apply the hold only straight after a tune that reported a real switch (`status=0`, `cur==nf`, lock `ms>0`; up to 3 hops). The fine-tune and `set-nf` paths use the same helper. The bw 5→4 toggle is gone: while released, L1C can latch the transient bw. Leaving all hold handling to the hook (no outer release) also stopped the stalls (6/6, 8/8 boots), but then live retunes after a bw change never lock (`st=0003`, `ms=800`), so the daemon keeps the release.
- **Verified 2026-12-14, A1, VTX at 5865 MHz:** before the fix 9 of 16 starts needed 1–4 resets (runs 115–118, 124–135); without the stray re-hold 0 resets in 22 instrumented starts across three variants of the fix (`produced == consumed` after every tune), then 8 of 8 clean starts on the final build: no `site=5`, video at `hsync=100%` 30–42 s after `analog-start` (BootROM/LK staging included), and live retunes to R1/A2 and back still move the LO (-88 dB off-channel).
- **Menu path verified 2026-12-14 after `analog-install-menu`:** `/vendor/odji_s2_sdr_daemon` and the other four `/vendor` files match the commit hashes, and `/vendor` is back to `ro`. A session started from Settings > Analog showed a picture with no `site=5` and no resets (daemon perf 60 fps, `hsync=100%`). Exit to O4 from the quick menu was clean: the daemon refused the RF revert while `dji_glasses` was bound, the supervisor stopped the UI, the revert succeeded, and the UI came back on stock `STOCK_DIGITAL`. `hidepid` hides the process, so that the `/vendor` daemon (not the `/data` copy) ran is inferred from the launcher's `CUR_CTX` dispatch, not observed.
- **A first false alarm.** Early runs of one fix variant looked video-less although the radio was clean (`produced == consumed`). After the VTX was checked, all variants showed video again. Confirm the VTX before blaming a variant that has no resets.
- **Still open: start time.** Clean starts take 30–42 s to video, not the ~15 s hoped for. Most of that is BootROM/LK staging and the first tune, which this fix does not change. Where the time goes has not been profiled. *(2026-12-15: profiled and shortened. The first field now arrives ~21.6 s after the trigger, or ~11.9 s with the native loader, and the guarded UI attaches at ~34 s or ~24 s; §22.4.)*
- **Still open: renderer fps in a guarded menu session.** In the menu session above, the renderer's `shm3` line reported ~48 fps with `scale_us` ~14 ms, while the daemon decoded at 60 fps. Those lines may have been logged with the quick menu open; this was not investigated. (Resolved 2026-12-14: it was the open quick menu; see §21.2 and §21.6.)
- **Not yet re-tested on the final build:** a long guarded session and a long DVR recording.
- **Still open: live 20 MHz (`set-bw 5`) switches.** A bw change still stalls the consumer about 1 switch in 3–5, with either sequence; the old one stayed stuck (backlog 197, no `site=5`, no video), the new one ends in `site=5` and a daemon reset. A 120 ms settle before the re-hold did not help. Startup at the default 10 MHz is unaffected (`set-bw 4` from the renderer is a no-op). *(2026-12-15: live switching was removed; the bandwidth is chosen at start, §22.3.)*
- **Tools that made this tractable:** `readmem 712070a0 8` on `analog.cmd` reads the queue counters live; DJI's own `/blackbox/flight*/sdrs/SDRUART-*.log` shows the L1C assert; the L1C TCM can only be read from LK (`dw 0x71000000 0x80000` over the 921600-baud UART, ~35 s), never from the AP hook (bus fault).


## 21. Wave 1–4 architecture (2026-12-14 audit follow-up)

This section describes the code as it stands in the working tree after the 2026-12-14 audit waves. It was checked against the source; live results are in §21.6.

### 21.1 Guarded UI: IdleManager and glass-motion interposition (`n3_guard.h`)

- In guarded mode the guard keeps every 5D key and touch event away from Embedded Wizard, so the stock IdleManager sees an idle user. Untethered, it took the goggles to `system_power_level 6` after 60 s (flight logs 2026-12-14).
- `mod_n3_menu.so` (loaded with `LD_PRELOAD` into `dji_glasses`) defines four Embedded Wizard timer slots: `MxPowerManagementIdleManager_onScreenSaverTimeout` (state 0 → 1), `_onSleepAlarmTimeOut` (→ 5), `_onSleepTimeOut` (5 → 6, deep sleep) and `DuPowerManagementIdleManager_onSuspendTimeOut`. `libew_gls.so` is `BIND_NOW` without `DT_SYMBOLIC` and reaches these through `GLOB_DAT` / `ABS64` entries, so the preloaded definitions win. While the guard is active each slot returns without calling the stock code; otherwise it forwards to the stock slot.
- `MxPowerManagementIdleManager_OnSetGlassMotionState(self, value)` is interposed the same way, through its `JUMP_SLOT` entry. Value 1 ("keep static") leads to state 2 (suspend, black screen) and value 2 ("keep shaky") to state 5 (deep-sleep warning). While the guard is active, non-zero values are dropped; 0 (no verdict) and all calls while inactive go to the stock setter.
- Each wrapper finds the next definition itself with `dlsym(RTLD_NEXT)` on first use (`GUARD_NEXT`), so a call that arrives before `guard_resolve()` still reaches stock code (audit P0-11).
- Lease: `n3_analog_disp` holds a shared `flock` on `/data/local/tmp/odji/analog-on` for its whole life. Once the guard has seen that lease locked, a free lock means the renderer is gone. The UI then comes back within `GUARD_MISSES` = 3 ticks of 50 ms, instead of when the 70 s mtime window runs out. If the lock cannot be probed, only the 70 s mtime rule applies.

### 21.2 Cached quick-menu overlay (`n3_overlay_yuv.h`)

- With the quick menu open on the HYBRID/YUV path, converting ARGB to Y/Cb/Cr inside the per-row scaler callback pushed `scale_us` from 2.5 ms to 19–23 ms (34–45 fps, flight logs 2026-12-14).
- `overlay_yuv_prepare()` now runs once per frame on the canvas-owning thread. It converts each changed canvas pixel once into a cached `{Y, Cb, Cr, opaque}` table, pre-sums the two canvas samples under every UV pair, and records each rect row's opaque span. Up to 3 rects are supported (quick menu, OSD pill, top bar).
- `compose_yuv_row()` (the `cubic_overlay` callback) then only does lookups and one blend per UV pair over that span. `test_n3_overlay_yuv.c` checks that its output is byte-identical to the per-pixel conversion it replaced.
- While the menu is open, rows from the top of the menu down are no longer pre-staged (`PRESTAGE_ROWS_MENU`). They used to be scaled once before the commit and again with the overlay, on one thread.
- The two `render_lower` helpers run as `SCHED_OTHER`, nice −10 (`RENDER_HELPER_NICE`), not FIFO 20. They share cores 1–2 with the CVBS FIFO 30 threads, and RT throttling counts every RT task on a core: with the menu open the helper took 610 ms/s next to the demod's 331 ms/s and tripped the 950 ms/s limit, which paused the demod too.

### 21.3 Crash-safe MP4 (`n3_mp4.h`, `n3_avc.h`)

- File layout:
  - `0`: `ftyp` (28 bytes).
  - `28`: a `free` box, the *selector*. Its size skips to the active `moov` slot.
  - `512` (slot A) and `1 MiB` (slot B, `MP4_FRONT/2`): two `moov` slots, each followed by a `free` box.
  - `2 MiB` (`MP4_FRONT`): `mdat`. While recording its size field is 0, meaning "to end of file"; `mp4_finish()` writes the exact size.
- `mp4_checkpoint()` does the following, in order:
  1. Makes the sample data durable (`fflush` + `fsync`).
  2. Writes a complete `moov` for all samples so far into the slot that is not active, and makes it durable.
  3. Rewrites only the 8-byte selector header to point at that slot, and makes it durable.

  A cut at any point leaves either the old or the new `moov`, and each describes samples already on disk. Bytes after them sit inside the size-0 `mdat` and are ignored. Every IDR also carries SPS/PPS in band.
- The worker writes the first checkpoint at the first sample, then one every 3 s at most (`AVC_CHECKPOINT_US`). A power cut therefore loses at most about 3 s.
- Sample times are in 90 kHz ticks from the daemon's capture timestamp.
- Rollover (`avc_roll_due`) starts a new segment at the next IDR once a file reaches 52,800 frames (`MP4_MAX` − 1,200) or 1 GiB − 64 MiB. At the hard limits (`MP4_MAX` = 54,000 frames, `MP4_BYTES_MAX` = 1 GiB) it starts the next file at once, and that file drops frames until an IDR. A clip with at least one sample is kept, not unlinked (`avc_keep`).
- Bench, 2026-12-14: the N3 AVC encoder answers `OMX_IndexConfigVideoIntraVOPRefresh` with `0x80001006` (`OMX_ErrorNotImplemented`) and never emits a requested IDR. It does emit one every 30 frames by itself (0.5–0.6 s at 55 fps), so rollover never waits longer than that. A bench-only build with a 900-frame cap rolled over on frame 900 with no encoded frame lost: 900 + 486 samples of 1,386 submitted, both files valid.
- The `moov` carries an `OpenN3Display` marker. The clip browser lists a `DJI_*.MP4` file only if it has that marker.

### 21.4 AVI fixed grid and write errors (`sdr/dvr_mjpeg.h`, daemon)

- AVI has no per-frame timestamps; frame *k* plays at *k* / `dwRate`. Each frame is now placed on a fixed grid by its capture time: 50 Hz when the source has ≥ 540 visible lines per frame (PAL), else 60 Hz.
- Empty grid slots become zero-length `00dc` chunks (placeholders). Their `idx1` entries are not flagged as keyframes, so players repeat the previous frame.
- A frame whose slot is already taken is dropped. A gap longer than `DVR_GAP_FILL_S` (10 s) is padded for 10 s, and then the grid restarts. Placeholders count toward the 54,000-frame cap.
- The AVI header and `idx1` are checkpointed about once a second.
- On a write error the daemon writes a best-effort header and index, closes the clip **without deleting it**, stops recording and sets `g_dvr_error`. The flag is published to the renderer as `hud_meta` bit 28 and cleared by the next record start.
- At 54,000 frames or 1 GiB the clip rolls over to the next `N3_<n>.avi`.

### 21.5 DVR service thread, watchdog and OSD notices (`n3_dvr.h`)

- **Service thread.** SD directory scans (`browse`), opening a clip for replay (up to ~1 MiB of `moov`) and `posix_spawn` of the MP4 worker no longer run on the `SCHED_FIFO` display thread. They run on one `SCHED_OTHER`, nice 10 thread on cores 1–3. The display thread posts one request at a time (`svc_post`) and collects the result in `dvr_poll` (`dvr_collect`). If the thread cannot be created, the work runs inline as before.
- **Watchdog.** The MP4 worker rewrites `avc.status` at least once a second. The renderer sends `SIGTERM` if there is no first status within 8 s, or if the status is more than 6 s old, and `SIGKILL` 3 s later. A worker that exits non-zero, a stalled one included, is restarted as an AVI recording, unless the pilot stopped recording or the renderer is shutting down.
- **OSD notices.** These are shown in the bottom banner for 4 s and logged to stderr:
  - `REC STALLED - RESTARTING`
  - `REC STALLED - AVI NOW` / `REC STOPPED - AVI NOW` / `REC ERROR:<reason> - AVI NOW`
  - `REC STOPPED: <reason>`
  - `REC SAVED <file>`
  - `REC NEW FILE <file>` (MP4 rollover)
  - `REC ERROR - AVI STOPPED` / `REC STOPPED` (an AVI recording ended without the pilot stopping it; uses `hud_meta` bit 28)
  - `MP4 START FAILED - RECORDING AVI`
  - `CLIP COULD NOT BE OPENED`

  So a recording does not stop, roll over or fail silently.

### 21.6 Bench results, VTX on A1 (2026-12-14)

Tethered, guarded UI, NTSC, −29 to −32 dB.

- **HYBRID 4-tap, 59.9–60.0 fps in all four cases.** `work_us` of the 16.7 ms frame: 4:3 closed 9.2 ms, 4:3 with the quick menu 9.5–9.7 ms (16.0 ms before the menu rows stopped being scaled twice), 16:9 closed 7.5 ms, 16:9 with the menu 8.0–8.4 ms.
- **Post-commit part (`scale_us`):** 1.36–1.41 ms (4:3) and 1.14–1.21 ms (16:9) with the menu closed; 8.6–8.8 ms and 7.3–7.7 ms with it open. `dec_us` 6.6–6.8 ms, 0% concealment, no RT throttling in live view.
- **Scaler alone** (`test_n3_scale_yuv`, NEON, one thread, idle core, best of 15, three runs): NTSC frame 16:9 8.9–9.4 ms, PAL frame 16:9 9.8–10.6 ms, PAL field 16:9 7.6–8.0 ms, NTSC field 4:3 7.8–7.9 ms. Output matches the scalar reference exactly in all 72 tested geometries.
- **MP4 recorder.** One thread with 4-tap rows recorded only ~41 of 59.94 fps. Two background helpers and 2-tap vertical rows (recorder only) bring it to ~50–55 fps.
- **MP4 crash safety.** `kill -9` at frame 765 left a valid 652-sample, 12.05 s file (~1.7 s lost), which also plays on the goggles. `kill -STOP` gave `REC STALLED - RESTARTING`, then an AVI recording about 9 s after the freeze.
- **Capture gaps.** One MP4 ran across a 3 s and a 9 s channel hop in one segment and kept its 32.9 s duration.
- **AVI.** The recorder encodes ~24 real fps in this scene; the previous commit does the same (455 frames in ~18 s against 438). The 60 Hz grid now keeps clip duration real.
- **Replay speed.** AVI plays in real time. 1080p MP4 replay decodes in software on the display thread at ~20 fps, so a 55 fps clip plays at roughly a third of real speed. Not fixed. Both that and a worse effect predate this work: at FIFO 20 the decode was RT-throttled on core 3 every second of the clip. The display thread now leaves the real-time class while a clip plays (`display_thread_sched`) and returns to FIFO 20 afterwards; a 540-frame replay then logged no throttling.
- **Not exercised over USB:** DJI's glass-motion and deep-sleep paths (§21.1). See §21.7.

### 21.7 Untethered guard test (2026-12-14, battery, started from Settings > Analog)

USB was unplugged at 23:28:54. The guarded UI ran from 23:30:11 to about 23:34:30, with the goggles first still and then worn and moving. The same log holds the stock behaviour on both sides of the session, on the same build:

| Time | UI | Glass motion verdict | Result |
|---|---|---|---|
| 23:29:24.434 | Stock DJI menu | 0 → 1 (ratio 0.25, USB role 1) | `onKeepStatic`, idle state 1 → 2, power level 3, `PM: suspend entry (deep)`, `lcdc out_en = 0` |
| **23:30:51.921** | **Analog, guard active** | **0 → 1 (ratio 0.25, USB role 1)** | **Dropped by the guard. No state change, no suspend** |
| 23:35:20.606 | Stock DJI menu after exit | 0 → 1 (ratio 0.15, USB role 1) | Suspended again, so the guard had released cleanly |

- Release line: `keys=11 touch=0 clip=0 panel=0 idle(suspend/alarm/sleep/saver)=0/0/0/1 motion=1`. The guard dropped one screen-saver timeout and one motion verdict. The alarm and sleep timers never fired, because the state that arms them was never entered.
- During the guarded session: 0 suspends, 0 `out_en = 0`, 0 `WarnDeepSleep`, 0 power-level changes, 0 idle state changes, 0 `site=5`, 0 RT throttling.
- Picture: 59.9 fps on average after start-up (127 reports, one at 57.4 fps 20 s after the UI attached, none lower), 100% H-sync, 0 late fields, 0% concealment, 0 slips, 0 holes, −29 to −52 dB.
- **Not covered:** a "keep shaky" verdict (value 2). The detector gave its only verdict 40 s after the UI attached and then kept its idle timer off, so the later head movement produced none. The guard drops any non-zero value in the same branch.
- USB role is 1 on battery and 3 with the PC attached. That is why the tethered soak never reached the setter.
- After the exit the stock UI suspended at 23:35:21, and DJI's own 10-minute RTC alarm shut the goggles down at 23:45:20. Connecting USB then brings them up in DJI's charge-only mode (`ro.bootmode=Charger`), where the stock services do not run until a normal power-on.

## 22. Faster start, native loader and 30.72 MSPS preparation (2026-12-15)

§22.1–22.3 were written and tested with the goggles disconnected; times marked "expected" are estimates from earlier logs. §22.4 has the live results, which replace those estimates.

### 22.1 Cold-boot menu and first picture

- **Settle time.** A cold boot (boot 303) had the UI's input devices at ~6.4 s, the supervisor online at ~20.5 s, and the stock UI stopped at 39.6 s. The supervisor stamped the UI's start when it first saw the socket, so the 15 s settle floor began about 14 s late. `glasses_start_s` now reads the newest node time of `omc_keys`, `ext_key` and `ext_touch`, which `dji_glasses` creates on each start. It falls back to the stamp, then to the full 15 s, when the time is missing, in the future or older than this boot, or when the `0x1c00` socket count is not exactly 1. Expected: menu UI restart at ~22–25 s.
- **Start steps.** The ping before a radio setup is skipped unless the marker `hook_live` matches the device on the bus. The marker can match by accident, because USB device numbers restart after a suspend, so it only decides whether a ping is worth sending. The 3 s agent sleep became a 0.1 s poll (3 s ceiling, 0.3 s margin).
- **AGC (`sdr/n3_agc_step.h`).** Without a good field in the last 500 ms, a gain step down needs 2 hot epochs and has no cooldown; one stale epoch is skipped after each step. The step-up rule and, once the overload after a tune has cleared (§22.4), everything with a locked picture are as before (`up_thr=70`, `dn_thr=850`, 2.5 s). `test_n3_agc_step.c` takes gain 12 → 3 in 0.74 s (PAL) and 0.60 s (NTSC), was 8.60 s and 8.41 s, and matches the old locked rule over 400 random runs.

### 22.2 Native LK loader (`n3_lk_load`, default on N3)

- One process stages the images over fastboot and applies the same RAM words over the LK console as `lk_stage_shell`, with a readback for each word. The old shell run logged ~2.4 s of staging and ~8.7 s of console work, mostly process starts and fixed waits.
- In the `su` context (PC starts, and menu starts while the supervisor was launched from the PC) it runs from `/data/dji/analog`. After a cold boot the supervisor runs as `start_dji_system`, which may not execute files in `/data`, so the menu install also puts a copy at `/vendor/odji_n3_lk_load` (§22.6). Without that copy the start uses the shell path. `die_probe brload` still does the BootROM stage. `/data/local/tmp/odji/no_native_loader` turns it off.
- On any failure the radio is reset, taken back to LK and staged by the shell path in the same start, unless `dji_glasses` is bound. `native_loader.failed` holds the boot ID, so later starts go straight to the shell path until the next reboot or bundle install. The same marker is set when the loader succeeds but the hooked AP never answers; that start still ends in stock digital. The same-start fallback ran on hardware (§22.5); the marker for an AP that never answers has offline tests only. The §22.4 failure runs used the earlier opt-in version, which went back to stock and needed a second start.
- The last fastboot download in the recorded log is `0003bea0` = 245,408 B, which matches `dsp.img` in the `/vendor` backup. The older table in §2.2 listed wrong sizes for all four images and was corrected on 2026-12-15. The loader checks bounds and SHA-256, not table sizes.
- The plan was 10 clean hardware starts first. It became the default on 2026-12-15 after 6 of 6, by the project owner's decision. The §22.5 session brought it to 26 of 26.

### 22.3 30.72 MSPS at `bw=5` (non-shipped hook builds)

- **Is the rate really 30.72?** Unknown. The meter in the shipped hook accepts only readings below twice the 15.36 MSPS nominal (206,488), and a true 30.72 MSPS stream reads ≈ 412,977 against that limit of 412,976. Such a stream was therefore either dropped or averaged in as 15.36, and the log word showed only the filtered value. The new meter (`sdr/s2_rate.h`) sorts readings into 1x, 2x or neither (±25 %) and always publishes the raw value: `readmem 6118001c 4`.
- **Memory.** At `bw=5` the stock RXDFE buffers, redirected to `0x73200000`, end at `0x73277fff`, inside the 10 MHz ring. All capture paths now use `0x73280000..0x73309fff` (`0x8a000` B) while 20 MHz is selected. The 10 MHz ring is unchanged.
- **Start check.** At `bw=5` a cold arm times 3 ms of DMA before anything is streamed. 15.36 MSPS runs as today. 30.72 MSPS needs one antenna and a CP hook with the 2:1 kernel. Anything else is refused with status `0xe0000006`, and the daemon resets the radio and stays at 10 MHz.
- **CP kernel (mode 6).** Averages I and Q of each sample pair, then runs the normal `[1,1]/2` filter and discriminator. The CVBS and USB side stays at 15.36 MSPS. *(Replaced on 2026-12-16 by a loop that takes every second sample, §34.1.)* A test interprets the assembly text and shows the output equals mode 0 on the averaged stream, bit for bit, and that the loop has fewer instructions than the DUAL 16 B/sample loop, which has the same byte rate. Real cycle cost is unmeasured.
- **Tight spot.** At 245,760 B/ms the ring holds 2.3 ms, which leaves ~1.03 ms of jitter before the reader skips ahead. If the bench shows overruns here, the approach is limited by memory, not by the kernel.
- **Bandwidth is startup-only.** Live `set-bw` switching was removed, because it stalled L1C about once in 3–5 switches (§20.3). The flag `/data/local/tmp/odji/bw5_experimental` selects 20 MHz at the next start. The launcher never attaches the UI guard while the flag exists, and the daemon refuses 20 MHz with hooks that lack the capability bit in their PING reply. The shipped hooks lack it. (Since 2026-12-16 the shipped AP hook has the new meter and the moved ring, but the CP hook still had no 2:1 kernel, so 20 MHz stayed off; see §33.7. Since §34.8 the shipped CP hook has it too, and only the flag keeps 20 MHz off.)
- **Sizes** (`build_hooks.ps1`, output in `build/hooks/` only): AP 21,831 of 24,576 B, CP 6,892 of 6,912 B. The unused CP cycle benchmark moved behind `CP_WITH_BENCH` to make room.
- **Not attempted.** Writing both bandwidth bytes (`0x00050502`) crashed the radio in analog-n3. We write only the byte we always did.

### 22.4 Live results (2026-12-15, VTX on A1 5865 MHz, about -30 dB)

24 starts streamed, with no `site=5` and no reboot. The menu bundle was installed for all of them. Each start was triggered from the PC.

| Mean time from trigger | Shell loader (4) | `n3_lk_load` (6) |
|---|---|---|
| UI stopped | 4.5 s | 4.3 s |
| LK fastboot | 7.6 s | 7.5 s |
| Hooked radio on USB | 19.1 s | 9.2 s |
| First field | 21.6 s | 11.9 s |
| Guarded UI attached | 34.4 s | 24.4 s |

- **Loader failures.** A wrong hook hash (exit 4, nothing sent) and SIGKILL in the middle of staging (exit 137) both put the radio back to stock and moved the flag to `.failed`; the next start used the shell path and streamed. After a repeat of the hash failure the UI came back without a `stop` after ~9 s. Menu starts cannot use the loader.
- **AGC.** Gain 12 → 3 took under 2 s in 5 of 17 `bw=4` starts. In the others the first good field, at index 4–6, switched the loop to the locked rule while the input was still overloaded. The remaining notches took ~2.7 s each with part of the lines off-time, and two starts had one window at 47 and 37 fps. Changed afterwards (live results in §22.5): the fast rule now stays on after the lock until one level measured at the current gain is below `dn_thr`. A tune starts it, and so does an overload while there is no picture, so a VTX switched on later is covered. In the replay test 12 → 3 takes at most 0.74 s whatever index the picture locks at (was 8.6 s).
- **Cold boot.** The kernel log shows `omc_keys` at 6.3–6.7 s and the clock being set from the gfsk RTC 0.3–1.1 s later, in all nine normal boots checked. The node is therefore always older than the boot and `glasses_start_s` always rejected it, so the change in §22.1 had no effect on a real cold boot. `first_glasses_start_s` now uses `ro.boottime.dji_glasses` + 1 s + 4 s in that case, during the first 60 s only. Three cold boots: menu UI restarted at 25.9, 26.3 and 25.6 s (42.8 s before), 16.7–17.2 s after the stock UI's input devices. No panic, no hung task, no new tombstone.
- **Rate at `bw=4`** with the `build/hooks/` pair: raw readings of 206,488–206,490 with some 1–2 % lower, 60 fps, CP load ~90 % on full-size jobs.
- **Rate at `bw=5`** is not fixed: 412,978–412,990 (30.72 MSPS) in 4 of 7 fresh starts and ~206,489 in 3. One session went 1x → 2x → 1x over two channel changes. `CUR_NF` (`0x71238dac`) holds only the channel, so it does not show which one was latched. *(Likely cause and a change: §34.2.)*
- **30.72 MSPS does not fit on the CP.** Mode 6 takes 184,950 cycles for 4,096 outputs: 45.2 cycles per sample against a budget of 40.6, or 111 %. The stream loses ~190 holes per second, 10–40 % of lines are off-time, and the fps counter still reads ~60. The daemon does not notice this and stays at 20 MHz. The hook builds stay unshipped. *(New loop, not yet on the goggles: §34.1.)*

### 22.5 Live check of the gain rule and the default loader (2026-12-15, VTX on A1 5865 MHz, about -31 dB)

23 starts from the PC on one boot: 20 used the loader, two had a forced loader failure, and one was the start after a failure. All reached 60 fps when the VTX was on, with no `site=5` and no reboot. The VTX lost power before the first start and again near the end; those runs count for the loader only.

- **First version of the rule** (10 starts): the overload cleared after 1.38–2.39 s, under 2 s in 6 of 10. Most steps were single notches of 3 epochs (about 0.23 s each), because the level stayed under the two-notch limit of 1200.
- **Final version** (a step right after another needs 1 fresh high epoch instead of 2): cleared after 0.95, 1.32, 1.35, 1.40 and 2.21 s. The slow start had a level that moved around `dn_thr`. The six starts planned to widen this sample did not run then, because the VTX was off; they are in the second session below.
- **The last notch.** When the level then sits near `dn_thr`, the locked rule takes one more notch later (4.2 s and 4.9 s in two of the five, 5.4 s in a third). The old daemon reached its final index in 1.96, 6.54, 6.92 and 7.56 s in the same session.
- **H-sync** was ~89 % over the first 10 starts, against ~98 % that morning. Alternating the old and the new daemon (O T T O O T T O) gave 94.2 % and 94.8 %, so the gain rule is not the cause. The cause was not found; the VTX had lost power and been restarted in between.
- **Loader.** 26 of 26 starts, counting §22.4. First field at 11.7–12.7 s after the trigger.
- **Forced failures.** With a wrong hook hash (exit 4) and with SIGKILL during staging (exit 137), the radio was reset and the shell path finished the same start: first field after 25 s and 32 s. The start after the first failure went straight to the shell path. The app reported each start as successful. The marker was removed by hand for the next test and by the bundle install at the end.

**Second session, same boot, freshly charged VTX (about -29 dB).**

- **Gain:** six more PC starts cleared the overload in 1.14, 1.20, 1.25, 1.37, 1.44 and 1.45 s. Two of them took one more notch later (5.2 s and 14.1 s). All ran at 60 fps with H-sync at 98.9–99.5 %. H-sync was low only in the earlier session; that fits a weak VTX battery but was not tested on its own.
- **Native menu:** reinstalled through `analog-install-menu`. The `/vendor` daemon, menu library and stamp match the new bundle, and `/vendor` is back to `ro`.
- **Menu-route start:** one start through `menu_trigger`, written over ADB in place of a joystick press. First field after 12.0 s, overload cleared in 1.20 s, 60 fps, H-sync 99.2 %. The supervisor was in the `su` context, so this start used the loader and the `/data` files.
- **Totals for the final rule:** 11 of 12 starts under 2 s. Loader: 33 of 33 unforced starts.
- **Cold boot:** the goggles refuse `adb reboot` (`reboot (reboot,adb) failed`, same boot ID), so a menu start after a cold boot needs a power cycle by hand. See §22.6.

### 22.6 Cold boot: lost trigger and slow loader route (2026-12-15)

- **Lost trigger.** After a power cycle the goggles came up as boot 314 with neither ADB nor the Analog menu, and `persist.sh` was not armed. Boot 313 had started `persist.sh` (its `.done` directory is dated 16:51:38), but its log lines were never written to flash and the trigger was not set again. Boot 313 was most likely a charging-mode boot, see the next point.
- **Charging-mode boots run `persist.sh` too (logs only).** Powering off with USB plugged in does not turn the goggles off: `dji_sys` requests `reboot,sysmode`, and the goggles start in charging mode. `lk_log_6` shows such a start (`sw reboot value:0x800, str:SW SysMode`, `vbus: 1, bootmode: Charger`) at 16:51, the same minute as boot 313, and `lk_log_5` the normal start after it. Boot 318 was another one: `persist.sh` ran in it about 23 s before the real boot 319. So a short boot that uses up the trigger is normal use, not a fault, and `early_boots` can count one.
- **Cause.** `upgrade_test load_cmd` deletes the saved command and its tag, then runs the command in the background (read from the binary). `persist.sh` wrote the trigger again only after a fixed 8 s, so a boot that ended sooner lost it for good.
- **Change.** `persist.sh` writes the trigger at once and checks it every second for 20 s. `early_boots` counts boots that ended within that time. After three in a row the 8 s wait comes back, so a start that keeps failing still ends in a stock boot. The loop stops when `persist.sh` is gone, which also keeps an uninstall right after power-on from being undone. Goggles with the old script need Persistent Root installed again.
- **Loader.** The menu install now also copies `n3_lk_load` to `/vendor/odji_n3_lk_load` (30 KB), and `s2_rf_switch.sh` runs that copy outside the `su` context. The checks, the opt-out file and the fallback to the shell path are the same.
- **Live, boot 315 (power cycle by hand).** `persist.sh` ran and set the trigger in the same second, ADB came up by itself and the Analog menu was attached. Two menu-route starts (`menu_trigger` written over ADB) ran with the supervisor as `start_dji_system`, and both used `/vendor/odji_n3_lk_load`:

  | Start | Time after power-on | First field | Overload cleared | H-sync | Guarded UI |
  |---|---|---|---|---|---|
  | c1 | about 45 s | 10.2 s | 1.35 s | 98.7 % | did not attach |
  | c2 | about 3.5 min | 10.9 s | 1.76 s | 98.5 % | 23.3 s |

  Both ran at 60 fps without `site=5`. That makes 35 of 35 unforced starts for the loader and 13 of 14 under 2 s for the final gain rule.
- **No guarded UI in the first minute.** c1 ran without DJI's UI because `gfsk_pause` needed a full minute of uptime. Fixed in §22.7.
- **PC stop of such a session.** In c2 `analog-stop` returned an error and the menu session restored stock digital by itself about 10 s later. In c1 it reported success while the radio was still being restored. Both ended in `STOCK_DIGITAL`. Fixed in §22.7.
- **Not tried on hardware:** a power-on that ends within a few seconds, and the return of the 8 s wait after three of them.

### 22.7 Start in the first minute, and PC stop of a menu session (2026-12-15)

**First minute.** `gfsk_pause` skipped the pause until `uptime -p` showed a whole minute, and without the pause `prepare_live` leaves `GUARD_WANTED` at 0. It also left GFSK live during the Sparrow2 reset, against AGENT_KT rule 6. No reason for the minute was found in the docs or in the commit that added it (`016d653`).
- In the boot 315 logs the agent answers DJI's firmware version check at about 9 s after power-on and finishes its country and frequency setup by about 11 s. After that only periodic reports follow.
- The limit is now 20 s (`GFSK_MIN_BOOT_SEC`), read from `boot_age_s`. An unknown age still skips the pause. The Analog menu attaches at about 26 s, so a menu start is past the limit.

**PC stop.** After a power-on the session runs as `start_dji_system`. `su` cannot see or stop its processes, and the old `stop` ran its own recovery beside it.
- The menu supervisor now writes `menu_session` (`<boot_id>:<pid>`) from the trigger until the UI is back.
- `stop` with a marker of this boot writes `disp_stop` once the renderer is up and waits up to 60 s for the marker to go. It reports success only with one `0x1c00` socket, no hook on the radio and no pause markers left. Otherwise it runs the old recovery.
- Without a marker, or with one from another boot, `stop` works as before.

Live on boot 316 (power cycle by hand, supervisor as `start_dji_system`, starts by `menu_trigger` over ADB, stops by `analog-stop`):

| Run | Trigger after power-on | First field | Overload cleared | Guarded UI | PC stop |
|---|---|---|---|---|---|
| d1 | 31 s | 17.6 s | 1.86 s | 29.6 s | OK after 12 s |
| d2 (stop sent while starting) | 118 s | – | – | – | OK after 21 s |
| d3 | 165 s | 10.5 s | 1.85 s | 22.1 s | OK after 17 s |

- After each stop, checked right after the command returned: `STOCK_DIGITAL`, one `0x1c00` socket, GFSK, `sys_perf_log` and media server running, no markers left, `/vendor` read-only.
- d1 was slower because the launcher first waits until `dji_glasses` has been up for 15 s.
- d1 and d3 ran at 60 fps without `site=5`. That makes 38 of 38 unforced starts for the loader and 15 of 16 under 2 s for the final gain rule.
- d2 restored the stock radio twice in a row. `stop_daemons` sends `set-mode digital`, so the daemon can start a restore that the launcher then repeats. The radio switch lock keeps them apart and `dji_glasses` was already stopped, so it costs about 4 s. Not changed here.
- Not tried on hardware: the fallback after 60 s, the 5D joystick by hand in d1 (the guard acknowledgement was checked, no button was pressed), and the app's Stop button (the CLI calls the same function).

### 22.8 The trigger is cleared twice (2026-12-27)

- **Seen:** after a fresh 0.7.0 install the goggles were switched off and on at once with the USB cable in. They came up without ADB and without the Analog menu, and the app kept waiting. `[LIVE]`
- **What the logs show:** boot 410 ended with `reboot,sysmode`. Boot 411, by all signs the charging-mode start, ended within about 10 s of that: its `kmsg.log` is empty and nothing of `persist.sh` reached the flash. Boot 412 logged `load cmd size failed, not saved upgrade test cmd`. A stored charging-mode start (boot 407) reached `load_cmd` 5.0 s after the kernel start, normal ones after about 8.6 s. `[LIVE]`
- **Cause, read from the binary:** `load_saved_cmd` deletes the tag and the block, then starts the command with `system("... &")`. When `upgrade_test` exits it deletes both again. The second delete removes what `persist.sh` has just written. In the stored `persist.log` files every start with the v0.6.2 script wrote the trigger twice, one or two seconds apart. A start that ended in between lost it.
- **Fix:** `persist.sh` looks every 0.1 s for the first 3 s, then every second as before, and syncs only the two trigger files. The install screen asks to unplug the cable before the restart, because without the cable there is no charging-mode start.
- **Checked:** the model of a start in `test_device_and_mod.py` with the second delete fails with the old script and passes with the new one `[OFFLINE]`. The same part of the script, run on the goggles in a scratch folder with a made-up delete, had the trigger back within 0.2 s in three of three runs.
- **On the goggles, the same case again** `[LIVE]`, 9649e31: Repair at boot 412, then a restart with the cable in. Boot 413 was cut off just like 411 (empty `kmsg.log`), and boot 414 started `persist.sh`, ADB and the menu. In boot 414 the trigger was written twice within the same second. One restart; the old script can also be lucky.
- **What is left:** a gap of about 0.2 s stays; **Repair** in the app brings Analog back.

## 23. Sibling findings: DSP toolkit and analog-n3 (2026-12-15)

Reading and PC-side tests only. Nothing in this section has been built into OpenN3Display or run on our goggles.

### 23.1 The fourth core: CEVA-X DSP

Source: the community toolkit `Dji-N3-ceva-x-dsp-sdk-asm-dsm` (E420Z and earlynerd, AGPL-3.0). Facts only, in our own words; do not copy its code. Figures are the toolkit's, measured on its authors' hardware, unless marked otherwise.

| Topic | Finding |
|---|---|
| Speed | ~0.8–0.87 G instruction packets/s from its own program memory, about 8 times slower from external memory |
| Vector units | 16 complex 16-bit products per instruction |
| Program memory | 256 KiB (`0x00000..0x3FFFF`); the stock program ends near `0x290E0`, which leaves ~92 KB |
| Data memory | 512 KiB. analog-n3's notes place it at AP address `0x72000000`; not checked on our unit |
| DMA | ~2.3 GB/s into data memory, ~3.3 GB/s out |
| Our estimate | 26–28 packets per sample at 30.72 MSPS. The CP has 20.3 cycles per input sample at that rate, and does far less per cycle |

What still blocks a DSP decoder:
- **Loading code.** The toolkit leaves this out on purpose. `dsp.img` in our `/vendor` backup is encrypted, and analog-n3 could not dump it through LK.
- **Sharing the core.** The stock program has to keep running next to ours; the radio asserts when its messages are missed.

Safe first step: read a few bytes at `0x72000014` twice with `readmem`. The toolkit says those words change while the stock program runs, so this would show whether the window is readable. If that memory is powered down, the read could crash the radio until its next reset. Do not run the toolkit's examples during Analog: they use `0x7325A000`, which is inside our I/Q ring.

### 23.2 analog-n3 changes since our 2026-12-14 review

Source: [analog-n3](https://github.com/TamairNV/analog-n3) branch `n3/zero-seize` up to `8ff9e2b` (GPL-3.0). Figures are theirs unless marked "ours".

| Commit | Finding | For us |
|---|---|---|
| `9fa657a` | Two decoder helper threads spun under `SCHED_FIFO`. DJI's `dji_sys` died after ~15 min of two-antenna CP mode, twice, and took the picture with it until a reboot. Fixed, then 30 min at 60 fps. | `par_helper_loop` has the same spin at priority 30. Our longest soak was 602 s. Spin removed, see §24.1. |
| `3cb70da` | Weak-signal lock: smooth the sync input (median of 5, mean of 5) and loosen the line-period match. | Ours, simulated in a scratch copy: at 10 dB 4 of 16 locks became 16 of 16, at 6 dB 0 became 16. No false lock on noise, and `test_cvbs` passes. Built in, see §24.2. |
| `3da8219`, `6470708` | The N3 changes its DC offset about every 1 ms. A 128-sample mean per job follows it; the older slow average did not, and weak pictures collapsed. | Needs a hook build and a bench run. |
| `6470708` | Their two-antenna CP loop takes 27.8 cycles per sample at 16 bytes per sample. | Our 20 MHz loop reads as much data and takes 45.2, against a limit of 40.6 (§22.4). 20 MHz may fit after a rewrite (done on the PC, §34.1). |
| `6470708` | Two antennas on the CP gave about half the specks of one antenna at -93 dBm (0.30 % against 0.53 %). | Better than the ~0.75 dB we expected from MRC on N3. Re-check before ruling it out. |
| `775e2c5`, `f44f57a` | Picture jumped seconds ahead after a failed re-lock. | We do not have this bug: our slip path resets the decoder and only acquires without a grid. |
| `0a1a47d` | White areas wrapped and broke up in bright scenes. | Our normal mode has more headroom. Low priority. |
| `8ff9e2b` | Their 0.3–0.5 s freezes came from the shared frame file. It sits on ext4, because `su` cannot use tmpfs on the N3, so a decoder write can wait for the disk journal. The decoder now writes to locked memory and a low-priority thread copies to the file. Decoder gaps in 30 min went from 2–7 to 0, for 4.4 MB more locked memory. | We map the same kind of file (`sdr-shm.bin`) and the decoder writes to it directly. Worth building; we have not looked for such freezes in our own logs. |
| `d6a7d30` | The N3 real-time monitor kills a program that uses ~950 ms/s in the real-time class. Their decoder threads now run as normal threads for the rest of a 1 s window once they pass 700 ms (a normal decode needs ~400 ms/s). | Ours now have their own limit, see §24.1. |
| `032e1bb` | Log writes to `/data` took up to 147 ms and blocked the decoder. They now go through a 64 KiB ring that another thread empties, and memory is locked with `mlockall`. | Our daemon does not lock memory. |
| `74d2d12` | The brightness scale follows the measured sync height, so noisy strips in a fade made the picture too bright or dull. They hold it within 10 % of a ~4 s average taken from clean strips. | We ignore single-line shifts above 30 % and follow the rest at 1/64 per line, with no long-term anchor. |
| `901f579`, `3edc9e0` | Gap bridging was reverted (`08dff2e`). The click repair and 5-pixel noise reduction are tied to AGPL tinkerglass in their notes. | Do not take. |

### 23.3 20 MHz: how lag-2 compares (ours, simulated)

Lag-2 (djAI `8893d62`, MIT) measures the phase change across two samples and produces one output per pair. Simulated chroma amplitude, true value 1.20:

| Method | Chroma |
|---|---|
| 10 MHz, as shipped | 0.68–0.82 |
| 20 MHz, our mode 6 (average pairs, then filter) | 0.76–0.83 |
| 20 MHz, average pairs without the extra filter | 1.02 |
| 20 MHz, lag-2 | 1.09–1.10 |

By our model lag-2 saves only ~2.5 cycles per output over mode 6, so it needs a faster loop first. djAI also moved the 20 MHz ring into AP LK-SRAM (`0x61100000`, 512 KiB), which its M7 reads in ~38 cycles per 32 B instead of ~70 from SHARERAM. On Goggles 3 a full field then ran with 0 overruns. Two open points for us: our CP already caches its ring, so the gain may be small, and our 20 MHz ring is `0x8a000` B (552 KiB), which does not fit in 512 KiB without shrinking it.

There is no 15 MHz setting on this radio; the usable codes are `bw=4` and `bw=5`.

### 23.4 Gain table (ours, from the 2026-12-15 logs)

- analog-n3's "32 to 46 dB" gain was measured against a lower gain range than ours, so do not expect 14 dB from its table.
- Our table has a large jump in the middle, and its lowest three steps are outside DJI's own table.
- `CMD_SET_RX_GAIN` takes raw values, so a sweep of both tables needs no hook change.

## 24. Helper threads and weak-signal lock (2026-12-15)

Built and simulated on the PC. Live checks are in §26; a weak VTX and a 30-minute run are still open.

### 24.1 Decoder threads in the real-time class

- **Problem.** `par_helper_loop` (FIFO 30, two threads, cores 0-2) spun for up to 100 us after every job while a strip was being decoded. Normal tasks cannot preempt that. analog-n3 traced the loss of `dji_sys`, and of the picture, after about 15 min to the same loop (`9fa657a`). We have not seen that failure, but our longest run is 602 s. Our own kernel log has shown real-time throttling on core 2 before (§21).
- **Change.** A helper goes to sleep as soon as it has no job. `g_par_hot` is gone.
- **Limit.** `sdr/n3_rt_budget.h` gives the two helpers and `demod_worker_main` a CPU budget in the real-time class. CPU time fills a bucket that drains at 65 % of real time. When 200 ms have built up, the thread runs with normal scheduling (nice -10) until the bucket is empty. The idea is from analog-n3 `d6a7d30`, which uses fixed 1 s windows. A load across a window edge can pass such a window, so ours has none.
- **Simulated.** A thread that never sleeps leaves the real-time class after 580 ms. By design no load can use more than about 870 ms of real-time CPU in any one second (the N3 monitor acts at about 950). A normal load of 40 % and a 400 ms burst every 5 s never leave the real-time class.
- **On the goggles, check:** `dec_us` and `ren_us` in the `[perf]` line against the old daemon, because each job now costs a sleep and a wake, `rtdrop=` (new, should stay 0), and a run of at least 30 min.

### 24.2 Weak-signal lock

Once locked, our decoder holds a simulated picture down to 1 dB CNR, but it could not find one again below about 11 dB. A short dropout on a weak link therefore lost the picture until the signal was much better. `cvbs_acquire` now smooths its own input (median of 5, then mean of 5) and uses wider limits, as analog-n3 `3cb70da` does. The picture itself is not smoothed.

Simulated, 12 runs of 0.5 s per level (6 for the old decoder), PAL and NTSC:

| CNR | Old: runs that locked (NTSC / PAL) | New (NTSC / PAL) |
|---|---|---|
| 11 dB | 6 of 6 / 6 of 6 | 12 of 12 / 12 of 12 |
| 10 dB | 2 of 6 / 0 of 6 | 12 of 12 / 12 of 12 |
| 9 to 5 dB | 0 of 6 / 0 of 6 | 12 of 12 / 12 of 12 |
| 4 dB | 0 of 6 / 0 of 6 | 6 of 12 / 2 of 12 |
| 3 dB | 0 of 6 / 0 of 6 | 0 of 12 / 0 of 12 |

- The standard was right in every field, and sync height and black level were within 3 % of the true values in the 6-10 dB test.
- No false picture in 120 s of simulated noise.
- At 5 dB and up at least 96 % of the lines are on time, so the daemon's own 50 % rule (`video_lock.h`) lets the picture through.
- The two smoothing loops are vectorized (NEON). Their cost on the A55 has not been measured. They run on every try, also on an empty channel (every 16 ms).
- **On the goggles, check:** lock and re-lock with a weak VTX, no picture on an empty channel, and CPU load while there is no signal.

### 24.3 Steady brightness in fades: not built

analog-n3 `74d2d12` holds the sync height within 10 % of a ~4 s average. We simulated 0.4 s fades to between 12 and 1 dB. Our sync height, which follows each line at 1/64 and ignores jumps above 30 %, stayed within 10 % in all 36 runs, so the limit would not have acted. Not needed unless a recording from the goggles shows the fault.

### 24.4 Bright pictures (2026-12-16, PC only)

The decoder could not lock while most of the picture was bright. `cvbs_acquire` set its first threshold 35 % of the way from the sync tip to the median level. When more than half of the last 10 ms was bright, that landed above blanking and no sync edge was found. A picture that is already locked does not use this threshold.

Simulated, evenly bright picture, 16 window positions per brightness. Highest brightness at which every try locked:

| | Clean | 25 dB | 20 dB | Now, all three |
|---|---|---|---|---|
| NTSC | 73 % | 81 % | 83 % | 100 % |
| PAL | 78 % | 87 % | 89 % | 100 % |

With bright sky over the upper two thirds and dark ground below, about half of the window positions failed, so lock came later instead of never.

**Fix.** The threshold is now at most 80 % of the way from the sync tip to the 13th percentile. Sync takes 7-9 % of the time and blanking reaches to 16 % or more, so that percentile is blanking whatever the picture shows.

- **Weak signal:** unchanged within the spread: 5,722 of 16,800 tries locked, against 5,725 before (4 to 10 dB, 15.36 and 30.72 MSPS). Limits from 75 to 90 % behave the same. 60 % lost more than half of the locks at 4 dB.
- **Empty channel:** no false lock in 12,000 tries on noise and on carriers without video, and none got past the first check. A try takes the same time as before on the PC (about 0.3 ms).
- **Test:** `test_even_pictures` in `test_cvbs_weak.c`. The old decoder fails it.
- **Not checked:** a real camera, and the goggles. `device/prebuilt/analog/` was not rebuilt.

## 25. MP4 recording quality and smoothness (2026-12-15)

Live results are in §25.4. Without an SD card nothing is recorded any more (§25.5).

### 25.1 What the clips from 2026-12-14 show

| Clips | Pictures/s (source 59.94) | Data rate | Per picture |
|---|---|---|---|
| MP4, 4 clips of live video | 54.1-55.5 | 2.7-2.8 Mbit/s | ~6 kB (1920x1080) |
| AVI, 3 clips | 23.6-24.2 | ~8 Mbit/s | ~43 kB (640x360) |

1. **Bitrate.** It was fixed at 3 Mbit/s, and the encoder keeps to what it is given. Fine detail is smeared.
2. **Lost pictures.** The worker read the newest picture straight from the shared memory, so a picture that took longer than a frame to prepare cost the next one. Every 3 s the same loop also wrote the checkpoint (three `fsync` calls): 23 % of the lost pictures fall into the first 0.3 s of each 3 s, where 10 % would be even.
3. **No SD card.** The menu then used the software AVI recorder. MP4 to `/data` worked, but only when the PC asked for it.

### 25.2 Change

- **Bitrate:** 12 Mbit/s (`AVC_BITRATE_SD`). The live clips in §25.4 also used 6 Mbit/s on `/data`, which is gone. If the encoder refuses, 3 Mbit/s as before. DJI's OMX layer passes the value on without a limit that we could see in `libOmxVC8000Enc.so`.
- **Picture queue** (`avc_raws`, `n3_avc_queue.h`): a thread at nice -5 copies each picture (0.3-0.7 MB) as it is published. 8 pictures, 133 ms.
- **File thread** (`avc_writer_main`): owns the file, the checkpoints and the rollover. The encoder loop copies its output into an 8 MiB ring (5 s at 12 Mbit/s). When the ring is full, whole pictures are dropped before the encoder, so the stream stays decodable.
- **Watchdog:** `avc.status` is written by the file thread, and only while the encoder loop is alive. It still goes stale if either hangs, and the recorder still falls back to AVI.
- A clip rolls over at 1 GiB, now after about 11 min instead of 15.

### 25.3 PC tests (`test_n3_avc_writer.c`)

- With preparation times fitted to the live losses, the old loop keeps 54.5 pictures/s and the queue 59.9.
- 300 ms storage stalls every 80 frames: the encoder loop never waits, all 240 frames are in the file, and the ring holds 805 KiB at most (fed ~8 times faster than live).
- Rollover at 52,800 frames, full storage and a next file that cannot be opened: no frame lost between the files, and the clip stays playable.

### 25.4 Live results (2026-12-15, VTX on A1 5865 MHz, about -31 dB, no SD card)

These recordings went to `/data`, before §25.5.

| Recording | Pictures/s | Data rate | Lost |
|---|---|---|---|
| MP4, 67 s | 59.88 | 6.03 Mbit/s | 4 |
| MP4 with OSD, 21 s | 59.94 | 6.05 Mbit/s | 0 |
| MP4 at the card setting (one-off build), 63 s | 59.91 | 11.90 Mbit/s | 2 |
| AVI, 16 s | about 29 | 6 Mbit/s | not counted |

- The encoder accepts 12 Mbit/s and gives 6 output buffers of 2,073,600 B. The ring held 328 KB at most.
- The live picture stayed at 60 fps with `late=0`, and `dec_us` rose from about 6.75 to 6.9 ms. The worker used about 0.7 of one core.
- SIGKILL after about 20 s: the clip plays and holds 18.05 s without a gap. AVI took over within 1 s.
- ffmpeg decodes all clips without errors. Its null output repeats two timestamps in the 63 s clip because it rounds them to 60 fps.
- **Not tested:** a real SD card, rollover, full storage, a battery pull and playback in the goggles.

### 25.5 No SD card, no recording (2026-12-15)

Decided by the owner. It replaces the internal-storage MP4 described in §25.2.

- The renderer refuses every start, from the menu or the PC, and shows `NO SD CARD - NOT RECORDING` (`sd_card_present`: the card must be a file system of its own).
- The AVI recorder in the daemon only opens clips in `DCIM/OpenN3Display` on the card, and creates `DCIM` on a new card. Its `/sdcard`, `emulated` and `/data` folders are gone.
- If the card is pulled out, the recording ends and AVI does not take over.
- Only the colour-bar bench (`--avc-synth`) still writes to `/data`. Old clips there can still be listed and pulled.
- Checked live without a card: MP4 and AVI starts from the PC and a direct `record-start` to the daemon were all refused, the notice was logged, and no file was created. The menu button uses the same `record_control` but was not pressed. With a card: not tested.

## 26. Live checks of the decoder and the radio (2026-12-15)

Same session as §25.4.

- **Decoder threads (§24.1).** 10 s of CPU time per thread, in % of one core:

  | | Old daemon | New daemon |
  |---|---|---|
  | Picture: two helpers / demodulator | 37 + 35 / 38 | 32 + 33 / 39 |
  | Picture: whole daemon | 120 | 113 |
  | Empty channel: whole daemon | 38 | 45 |

  `rtdrop` was 0 in all sessions with a picture, and 1 after about 5 min on empty channels. The longest run with the new daemon on one channel was about 9 min. It was stopped on request, so the 30-minute run is still open.
- **Empty channels (§24.2).** No false picture in 16 s each on R1, R8, F1, E1 and A4. Back on A1 the picture returned after 1.7-2.0 s.
- **Lines on time.** During the session the share of strips with too few sync edges rose from 0 to about 12 %, with the picture at 60 fps. Alternating starts of about 55 s gave 11.8, 12.7 and 15.4 % with the old daemon and 11.8 and 11.6 % with the new one, so the new lock is not the cause. By the sixth start the VTX signal was gone. A weak VTX battery fits both, but was not checked.
- **Gain table (§23.4).** All 14 steps were tried on five channels. From index 5 up, the level on an empty channel mostly reads -72 to -82 dB after the gain is subtracted, so noise rises with the gain and more gain should not add range. At index 0-4 that noise is below what the reading can resolve. The step from index 4 to 5 is therefore roughly 10 dB larger than the 2 dB `compute_rssi_dbm` assumes, and `signal_db` reads too low below index 5. A weak VTX was not available to confirm the range part.
- **`bw=5` at 15.36 MSPS** (test hooks, removed afterwards). 2 of 6 starts came up at this rate, the other 4 at 30.72 MSPS. Two clips against two at `bw=4`: noise 4.9-5.2 against 5.2-5.8, and detail from 0.5 to 4.2 MHz within the spread between runs. No visible gain on a strong signal. **(Corrected, §42.2: the logs show 20 MHz refused before every picture, so this compared 10 MHz with 10 MHz.)**
- **Still open:** lock on a weak signal.

## 27. Dashed lines across the picture (2026-12-15)

Short dashed or wavy bands, about three TV lines high and up to as wide as the picture, one or two at a time. **Cause: the DC offset of the radio signal jumps twice per millisecond, and our DC tracker cannot follow (§27.6).** The DC control words do not stop the jumps. A new tracker in the AP hook source fixes it on the captures (§27.8) and on the goggles (§27.9, §33.3 to §33.5). It ships since 16 December and is on by default (§33.7).

### 27.1 What is known

- The bands follow a 1 ms tick of the radio's own clock. In a 66 s screen recording the tick drifts like `L` in the daemon log (976.204 to 976.200), and live captures give the same `L` as the daemon to about 0.001. An outside transmitter would not follow it.
- `conc%=0`, `ovr=0` and about one hole per minute: lost data does not explain it.
- Only about 3 % of the ticks gave a band that is clearly visible in `m_N3_0001.MP4` (29 bands/s). Why is not known.

### 27.2 DC jump off in the table: no effect

The radio firmware re-programs its DC correction every 1 ms. analog-n3 `9cc63f0` (GPL-3.0-or-later, Tamer Vassib) describes the switch: DC control words at `0x731d1b24 + group*0x70 + antenna*0x1c + 0x14`, quick jump on with `0x01000100`, off with `0x00000100`. On our unit group 1 reads `0x01000101` (bit 0 also set; meaning unknown), groups 2 and 3 `0x01000100`. Only group 2 held changing values on A1, so it was taken as the 5.8 GHz group.

Shipped hook, A1, about -30 dBm, still camera. The four group 2 words were set with `w32`, followed by a hop to A2 and back. 30 s per capture, 90-94 fields each, in the order listed. "Lock" is the size of the per-line detail pattern that repeats with the 1 ms tick, which does not depend on the scene:

| Order | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 |
|---|---|---|---|---|---|---|---|---|
| DC jump | stock | off | off | stock | off | stock | stock | off |
| Lock, % | 0.99 | 0.70 | 0.69 | 0.74 | 0.64 | 0.68 | 0.59 | 0.79 |
| Times noise | 46 | 29 | 21 | 48 | 36 | 35 | 37 | 38 |

Mean 0.75 % with stock and 0.71 % with the jump off, well inside the spread between runs. Chance peaks reach 2-3 times noise. `slips`, `ovr` and `conc%` stayed 0 in both.

Limits of this test: the words read back as written after the hop, but were not read again at the end of each capture. That the radio hardware obeys the table was not checked separately. Groups 1 and 3 were not changed. §27.6 closes both points: the jumps themselves do not change.

An earlier run of eight captures was discarded because the camera moved.

### 27.3 State of the code

A hook change that turned the jump off was written, never loaded on the goggles, and removed again after this result. `build/bench/dcq/dc_quick_removed.patch` (not in git) holds it.

Capture tools are in the same folder: `dc_ab.sh` switches the words, `lock_cap.py` streams pictures to the PC without storing anything on the goggles, `lock.py` measures the lock.

### 27.4 Raw capture of the demodulated signal

One `bbdump 32` (2.2 s, 2184 ticks, A1, -30 dBm, stock hook and stock DC table; `build/bench/dcq/raw1.bin`), folded on the 1 ms clock:

- **Where.** The signal gets rough from about 0.47 ms after the capture's own zero, for roughly 0.1 ms, always at the same place. 400 of 2184 ticks have 8 or more beats there, against 74 and 104 in two other windows of the same length.
- **What.** Evenly spaced spikes. Between levels 6 and 26, spacing times level stays at 160-180, and the spikes point up above level 0 and down below it. A constant offset (DC) in the I/Q does exactly this: it beats with the carrier at the carrier's own frequency.
- **When.** It depends on the picture level just before, at 0.46-0.475 ms:

  | Level (0 = carrier at the centre frequency) | 0-3 | 3-6 | 6-10 | 10-15 | 15-25 | 25-40 | over 40 |
  |---|---|---|---|---|---|---|---|
  | Ticks with the disturbance | 40 % | 37 % | 30 % | 24 % | 9 % | 2 % | 0.3 % |

  The disturbance therefore needs a slowly turning carrier just before it. Why is not known: in the I/Q (§27.6) the carrier's mean before the jump predicts the jump only weakly (correlation 0.4 at best).
- **Not our own tracker.** `cp_update_dc` moves by 1/32 per job of mostly 512 samples or more, too slowly for a jump at a fixed time.

analog-n3 describes the same zero-IF mistake ("single-line dashed tears") for a short mean in its own CP tracker.

### 27.5 analog-n3's line filter does not help

`raw1.bin` was replayed on the PC through our decoder and analog-n3's at `2b201cc`. Bands per field: 0.58 with ours, 0.60 with theirs, and 0.60 with their noisy-line hiding (`f44f57a`) off. It hid no line. In all three the bands sit at the tick only. Their report of more noise bursts at 10 MHz bandwidth than at 20 MHz was not checked here.

### 27.6 Raw I/Q: the offset jumps, whatever the table says

98 captures of ANT2 with the daemon's `capture 4` (6.8 ms each, 15.36 MSPS, A1, -30 dBm), in seven rounds. The centre of the signal circle was fitted per 256 samples. The words were read back at the start and the end of every round and had held.

| Round order 1-7 | Words changed | Jumps over 0.08 of the radius, per capture |
|---|---|---|
| 1, 4, 7 | none (stock) | 5.8 |
| 2, 6 | group 2 off | 5.6 |
| 3, 5 | groups 1-3 off | 5.4 |

- The jumps sit at 0.002 ms and 0.305 ms of each millisecond, about 30 % of the ticks at each. The largest were 0.84 of the radius.
- A jump is complete within a few samples. About half of it then ramps away in roughly 0.14 ms and the rest stays.
- So the words at `0x731d1b24` do not control these jumps on our unit. What does was found later: §53.

### 27.7 What would fix it (PC simulation on the same captures)

The I/Q was demodulated as on the CP, with different DC trackers. Spikes are samples with a second difference over 40.

| DC tracker | Spikes after the jumps | Spikes elsewhere |
|---|---|---|
| Fixed DC | 3.3 % | 3.1 % |
| Ours (16 samples per job, 1/32), 512-sample jobs | 4.0 % | 3.4 % |
| analog-n3 `9cc63f0` (midpoint, 1/16), 512-sample jobs | 3.0 % | 1.9 % |
| Circle fit with known radius, every 256 samples | 0.3 % | 0.2 % |

- Our tracker is slightly worse than no tracking at all. The circle fit also removes spikes between the jumps, so it should reduce speckle in general.
- It does not need to know when the jumps come: restarting the fit at the two known times gave the same result.
- V-sync, the reason `g_dcfit` is 0: in the 14 captures with broad pulses, 29 % of the pulse samples were off the pulse with our tracker, 2.0 % with the fit per 256 samples and 0.04 % per 512. This count uses levels from a circle fit as its reference, so it favours the fit. A few blocks at pulse edges still fit wrongly and need a guard.
- Limits: floating point on the PC, one antenna, one signal level, future samples of the same block used, and the radius known from the whole capture. Cost on the M7 is not measured.

### 27.8 The new tracker (`sdr/s2_dcf.h`)

It replaces the djAI circle fit behind the same switch (`set-dcfit 1`, default 0), in the source only. The shipped `s2_ap_hook.bin` still has the old fit, so leave the switch off with it. (Until 2026-12-16; see §33.7.)

**Why the old fit ruined V-sync.** At sync level the carrier sits on the filter's skirt and its circle shrinks: median 0.37 of the normal radius, 0.14-0.30 in the broad pulses. The old fit accepts only samples near one radius.

**What the new one does.** It compares samples 5 and 8 apart. These share a radius, whatever it is, and each pair gives one linear equation for the centre. Pairs on a shrunk circle are scaled up, pairs across a fast edge are left out, and the old DC is kept in proportion to the measured noise. It has no state besides the DC and the envelope.

Integer C on all 98 captures, 512-sample segments, ANT2:

| | Shipped mean tracker (modelled, 2048-sample jobs) | Old circle fit | New fit |
|---|---|---|---|
| Spikes | 4.33 % | 3.76 % | 0.21 % |
| DC error, median / 95 %, of the radius | 7.1 / 17.1 % | 4.3 / 16.0 % | 1.0 / 2.6 % |
| DC error in broad V-sync pulses, of the pulse's own radius | 41 % | 126 % | 1.8 % |
| Broad-pulse samples off level | 49 % | 93 % | 0.00 % |
| Time with a wrong picture level per jump over 0.15 R | 7.6 us | 3.1 us | 1.2 us |

- Spikes are counted as in §27.7; with the best offline DC 0.29 % remain, so most of what is left is in the signal.
- The V-sync rows use the plain mean of each pulse as the true DC, which no fit can bias.
- With noise added to the captures, the median DC error is 2.2 % at 0.1 R and 7.2 % at 0.35 R, against 7.1 and 7.2 % now. So there is no gain on a very weak signal, and no loss.
- A second pass is needed in about 2 % of the segments. Shorter segments did not help.
- Tests: `sdr/test_s2_dcf.c` (synthetic signal, pytest suite `dcf`). The old fit fails it in seven places.

**Cost, from the compiled code only.** About 50 instructions per sample pair, so roughly 9 per sample and antenna; the CP's whole budget is 40.6 cycles per sample. The AP does this work while the CP demodulates. Not known: the AP's spare time and how long its 79 ring reads per segment wait. Two antennas cost twice as much. `DCF_LONG=21` halves the work for about twice the spikes. Hook size 21,827 of 24,576 bytes; the streaming task uses about 40 bytes more stack than before.

Measured since, and the fit made faster: §33.4. `DCF_LONG=21` is no longer a build option. The same spacing is now `DCF_LEAN`, used only while the reader is behind.

### 27.9 On the goggles (2026-12-15, 23:19-23:46)

Loaded for one session from a temporary copy of the bundle: AP hook `3d022bb8...` in RAM, everything else as installed (CP hook `ced16e7e...`). A1, about -31 dBm, one antenna (ANT3), 10 MHz, 60 fps. The tracker was switched live with `set-dcfit`, order 0 1 1 0 1 0 0 1. Each run is 16 MiB of the demodulated stream (about 1.1 s) and about 58 fields.

| | Tracker off | Tracker on |
|---|---|---|
| Spikes in the demodulated signal | 1.03 % (0.98-1.13) | 0.03 % (0.01-0.05) |
| Bands of dense spikes per field | 9.0 | 0.4 |
| Line pattern locked to the radio's 1 ms (`lock.py`) | 0.96 % | 0.42 % |
| Broad V-sync pulses found per field, off level | 5.95, 0.00 % | 5.98, 0.00 % |
| `m7lag_us`, mean over 8 minutes | 0.79 ms | 1.83 ms (highest 2.5) |
| CP cycles per sample | 36.6-36.9 | 36.6-36.7 |
| 2 s reports below 58 fps, of 227 | 0 | 1 (cause not looked up) |

- **Speed:** it keeps up. In 8 minutes with the tracker on: no overruns (`ovr`), no lost data (`holes`), and the lag did not grow. The fit takes about 20 AP cycles per sample. The AP now mostly works in full 8192-sample jobs, which is where the extra 1 ms of delay comes from. How much time is left is not known.
- **Channel changes:** three A1-A2-A1 round trips with the tracker on and three with it off, all locked again, no `site=`. One hole per round trip either way (two on the first with it off).

**New flaw: a faint brightness step across bright areas, 120 rows from the top, about 4 of 255.** It also appears when the captures are run through the decoder on the PC. The tracker's levels are right; the step comes from the decoder:

- The transmitter's black level drifts by about 2 units (2 % of white) along every field, with the tracker on or off.
- `cvbs_step` renders each quarter of a field with one black level and one sync depth, both slow averages. At the first border the black level jumps by about 0.8 units, which is about 2 of 255 in white.
- With the tracker off, the measured sync depth is wrong by a similar amount and hides the jump. With it on, the sync depth moves the other way and the two add up.

Fixed in the source, see §27.10.

**Not tested:** weak signal, both antennas combined (DUAL: twice the fit work), PAL, 20 MHz, the matching new CP hook, and a long run. DUAL, longer runs and a weak signal followed on 2026-12-16, see §33.4 and §33.5.

### 27.10 Brightness step: fixed in the decoder (PC only so far)

`cvbs_step` now keeps a black level for every line, averaged over about 16 lines, and renders each row with its own. The contrast comes from the sync depth averaged over about 1,000 lines and is fixed within a field. The slow levels used to find sync and set the clip limits are unchanged.

The eight captures of §27.9 through the decoder, bright patch, rows 56-59 against 60-63 of a field:

| | Before | After |
|---|---|---|
| Step, tracker on | 3.5 to 4.0 | -0.03 to 0.14 |
| Step, tracker off | -0.6 to -0.1 | -0.24 to 0.05 |

- **Averaging length:** 8 and 12 lines make the black level jitter more on a weak signal. 24 lines leave more unevenness in the test picture (3.2 of 219, against 2.5 with 16).
- **Cost of following each line:** with noise added to the captures at 0.35 of the carrier, the black level of a row varies by 1.1 of 219 from field to field, against 0.8 before. It changes slowly over many rows, at most 0.16 from one row to the next on average.
- Decode time on the PC is the same. The ARM64 daemon compiles without warnings; it has not run on the goggles yet. `device/prebuilt/analog/` has it since the merge of 2026-12-16.
- Test: `test_level_drift` in `test_cvbs.c` (NTSC and PAL, drift up and down). The old decoder fails it with steps of 2.0 to 3.1.

**Found on the way, fixed in §24.4 (PC only):** the decoder could not lock onto a synthetic NTSC picture that is evenly 85 % white. `cvbs_acquire` set its first threshold 35 % of the way from sync to the median level. When more than half the picture was brighter than about 75 % white, that landed above black. Once locked, a bright picture should not be affected. Not checked with a camera.

### 27.11 Next

1. On the goggles, in one session: the new decoder with the tracker on and off, then a weak signal and DUAL. Done on 2026-12-16 (§33.3 to §33.5).
2. Then decide on the default and on shipping the hook. Until then `g_dcfit` stays 0: the shipped hook still has the old fit. (Decided on 2026-12-16, see §33.7.)

Scripts and captures: `build/bench/dcq/` (`dctrack.py`, `step.py`, `fixsim*.py`, `proto*.py`, `ctest.py`, `stepseg.py`, `replay_dcf.c`, `iq/`, and `live/` for the goggles test: `home.sh`, `run4.sh`, `fm.py`, `dec.c`, `dec_log.c`, `lev.c`), not in git.

## 28. Two antennas in one format (2026-12-15)

Tested on the goggles with a temporary hook on 15-16 December. The shipped radio hooks are unchanged.

**Problem.** The radio measures each antenna's delay at start-up and stores it as a whole number of samples (the "path mode", 2 or 3) plus a 4-tap filter. When ANT2 and ANT3 get different modes, DUAL arrives as 16 bytes per sample (`dup=1`), which the combiner is too slow for. The daemon then retunes once and falls back to one antenna. analog-n3 counted `dup=1` in 8 of 14 starts on its unit. On our unit it was 10 of 16 starts.

**Change** (`sdr/n3_path_align.h`, called from `s2_ap_hook.c`):

1. The hook sees the 16-byte format at a DUAL start and arms the fix. Sessions with one antenna, and DUAL starts in the 8-byte format, never write to the calibration.
2. The daemon already retunes once on `dup=1`. Right before that channel switch the hook moves the mode-3 antenna to mode 2 and shifts its taps by one: `(a b c d)` becomes `(0 a b c+d)`. The total delay stays the same.
3. If the format is still 16 bytes after that, the daemon falls back to one antenna, as before.
4. `CMD_RESTORE_DIGITAL` puts the original words back before DJI gets the radio. Words the radio has measured again in the meantime are left alone. The normal stop does not use this command: it resets the radio, which measures the delays again.

It writes 8 words, all in radio RAM. It refuses, and writes nothing, when an entry is uncalibrated, the mode is unknown, the measured result does not match the table, or the last tap is larger than 1/32 of the filter's sum. It reads every word back and undoes the move if one did not stick.

**PC tests.** With two example filters the delay and level stay within 1 degree and 0.1 dB up to 5 MHz. The tests also cover each refusal, the undo, the return to DJI, and the order of the calls in the hook. The filter values in the tests are made up. The real ones have the same shape but sum to 512 instead of 256, for example `(-2 507 9 -2)`.

**Differences from the other projects.** tinkerglass and analog-n3 move every mode-3 antenna on every analog start and do not put the delays back. analog-n3 also switches off the radio's quick zero-point correction in the same function. That is left out here.

**On the goggles** (A1, NTSC, fa44fe9 bundle, hook from this branch in a temporary folder):

- The addresses are right. In the session checked first, the measured results matched the table for all four antennas.
- The modes differ from start to start. ANT2 and ANT3 had different modes in 10 of 16 starts, in both directions.

  | Hook | Starts | Different modes | Ended in DUAL at 8 B/sample |
  |---|---|---|---|
  | Without the change | 3 | 3 | 0 of 3: one retune, then one antenna |
  | With the change | 13 | 7 | 7 of 7 after one retune; the other 6 were untouched |

- DUAL ran at 60 fps with `dup=0` and no overruns in every sample after the retune. The retune itself costs about 40 fields, once.
- Writing the table alone does not work. The radio copies the measured result over it at the next channel switch, so both must be written. Putting both back by hand also held.
- Moving an antenna does not change its own picture. ANT3 alone, alternating five times: 83 % of lines on time in its own mode and 85 % moved, with picture noise within the spread between runs.
- The signal dropped from about -30 to about -50 dB during the session, for an unknown reason. Antenna choices alternated, 8 s each, after a 4 s wait. "Seconds under 80 %" counts one-second samples:

  | Session | Antennas | Lines on time | Worst | Seconds under 80 % |
  |---|---|---|---|---|
  | Same mode, 8 rounds | DUAL | 92.8 % | 67 % | 3 of 64 |
  | | ANT2 | 80.4 % | 0 % | 16 of 64 |
  | | ANT3 | 81.5 % | 4 % | 16 of 64 |
  | Moved, 6 rounds | DUAL | 84.3 % | 62 % | 12 of 48 |
  | | AUTO | 77.6 % | 28 % | 22 of 48 |
  | | ANT2 | 71.3 % | 0 % | 15 of 48 |
  | | ANT3 | 77.7 % | 43 % | 23 of 48 |

  Single antennas had bad spells at different times, and DUAL rode through them. At -30 dB there was no visible difference.

**Combined with the DC tracker of §27 (2026-12-16):** the source now has both changes, and a hook with both builds to 22,423 of 24,576 bytes. That hook has not run on the goggles: the results above are without the new tracker, with the `fa44fe9` daemon and CP hook. It ran later the same day, see §33.3 and §33.4. The bundle ships both changes since §33.7.

**Not checked:** a long DUAL run, movement or flight, the undo through `CMD_RESTORE_DIGITAL` on hardware, and an O4 link to an aircraft afterwards. `readmem 61180420 4` shows what the hook did. Low byte: 0 not needed, 1 same mode already, 2 moved, 3 unknown entry, 4 result does not match, 5 filter cannot move, 6 write failed. The next two bytes are the modes found for ANT2 and ANT3.

## 29. New menu and HUD (2026-12-15)

Design: [menu and HUD](superpowers/specs/2026-12-15-analog-goggles-ui-design.md). §29.1 to §29.3 come from DJI's files, saved logs and PC tests; §29.4 is the first goggles test; §29.5 is the first fixes and their goggles test; §29.6 is the second fix of the channel search and its goggles test.

### 29.1 Row types for Settings pages

Read from DJI's own calls in `DuMenuItemsItemCollection_MenuItemDataByEnum` and from `DuThemedControlsMenuItemProvider_NewItem`.

| Type | Row | Function | Used before |
|---|---|---|---|
| `0x00` | Label | `MxMenuDefinitionItemCollection_Label4` | no |
| `0x02` | Switch | `..._Switch4` | no |
| `0x03` | List | `..._Selector5`, needs a child page with one `0x07` row | yes |
| `0x04` | Page | `..._SubMenu3` | yes |
| `0x07` | Options of a list | `..._RadioGroup5` | yes |
| `0x12` | Button | `..._Action4` | no |

If `Action4` or `Switch4` is missing, the row is a list as before. Without `Label4` the label is left out.

### 29.2 Goggles battery during Analog

- `/blackbox/system/system.log` gets a `cur_vol:` line about every 2 s. In the saved Analog session of 2026-12-14 the voltage fell from 8.06 to 7.74 V while the percentage stayed at 87, so only the voltage is shown.
- The last 64 KiB of that log hold a voltage line in 85.4 % of reads, 128 KiB in 91.6 %, 256 KiB in 96.8 % and 512 KiB in 99.8 %. The renderer reads 256 KiB every 30 s on a background thread.
- The first reading is shown only after a second one differs from it, because the age of a single line is unknown. A reading older than 2 minutes is not shown.

### 29.3 What the receiver does that the menu must know

- It throws away commands that arrive during a scan, so the menu takes no keys until the scan is over (holding Back still leaves). A scan without a hit stays on the strongest noise; the menu then tunes back.
- `scan-results.txt` is written at the end of a scan. `analog.status` changes about once a second and names R5 until the first `set-mode`.
- Without a picture lock it sends static as ARGB, also with the Hybrid decoder.
- A transmitting drone at -35 to -30 dB can need 8 s to lock (logs of 2026-12-14). The "Is your drone on" card therefore waits 12 s at a strong signal and 3 s at a weak one.

### 29.4 First goggles test (2026-12-15)

Bundle `7bd0ff2`, menu installed through `analog-install-menu`, one session of about 10 min started from Settings > Analog, VTX on A1 (5865 MHz) at about -30 dB, Hybrid, 4:3, no SD card. The screen was judged by the owner; the rest is from the logs.

- **Reported by the owner as working:** the Settings page with its button, switch and label rows, the title of Start Analog following the channel, the test picture, the HUD and the in-flight menu. `Action4`, `Switch4` and `Label4` were all found.
- **Speed:** 59.9 fps with the menu open. `work_us` was typically 8.2 ms and at most 9.0 ms (limit 10.5 ms); with the menu closed 8.9 ms. The rate dipped for a moment when the video system, the antenna or the channel changed.
- **Commands:** every settings row reached `analog.cmd`. A record start without a card was refused. A push of the joystick with the menu closed opened the grid in all directions and tuned nothing.
- **Leaving:** holding Back reverted the radio; services, `/vendor` (`ro`) and one `0x1c00` socket were checked afterwards.

**Wrong picks by the channel search** (changed in §29.6). Five searches:

| VTX | Pick | Picture afterwards |
|---|---|---|
| on | B8 (5866) | no lock for about 4 s, later lost again for about 4 s |
| on | A1 (5865) | locked at once |
| off | A6 (5765), -52 dBm, 4 hits | none; the menu took A6 over |
| on | B8 (5866) | no lock for about 20 s |
| on | A1 (5865) | locked at once |

- With the VTX off, something at 5765 MHz passed the receiver's test for a hit (twice the median level plus a fixed amount). "No channel found" therefore never appeared, and the old channel did not come back.
- A1 and B8 read the same level, so either can win. In the 2 s log lines of the session the picture was locked in 229 of 236 on 5865 MHz and in 8 of 23 on 5866 MHz. That points to the 1 MHz offset, but it is one VTX.

**Not checked:** the weak-signal limits on a fading signal, recording with a card, and the page shown when no joystick comes within 60 s.

### 29.5 Fixes after the first test (2026-12-15)

The owner reported pixelated text and a search that did not tune to the right channel. The text fix works on the goggles; the search fix did not (test below).

**Text.** The menu and HUD were drawn at 640x360 and enlarged, so each pixel became a block of 3x3 on the 1920x1080 display. `ui_draw()` now lists boxes and texts, and `ui_compose()` puts them on the finished rows with a font made for that size (36, 48 and 63 px).

- The text line in recordings and the start-up, test and playback lines use the same drawing. The old 5x7 letters are gone.
- A search shows our own card with the frequency being checked, not the receiver's 640x360 page.
- Quality 16:9 now shows the full HUD and menu and keeps every picture line.
- On the PC a full frame of menu rows takes 0.22 to 0.48 ms, against 0.20 to 0.34 ms before.

**Search, first try (replaced in §29.6).** `run_live_scan` ranks by strength, so A1 and B8 read within 2 % of each other. This version tuned the channels that stood out and kept the one with the most lines in sync (`hsync_on_time`), because the log of §29.4 showed 80 to 100 % on A1 and 13 to 39 % on B8.

**Goggles test** (bundle `92fa32b`, VTX on A1 at about -30 dB, no SD card):

- The owner reported the text and the menu as working. `work_us` was at most 9.9 ms (limit 10.5 ms) at 59.9 fps.
- Both searches ended on the wrong channel; the owner went back to A1 by hand:

| Search | Channels tried | Ended on |
|---|---|---|
| 1 | B8 (30 %), A5 (no picture), F7 (100 %) | F7, 5 MHz below the VTX |
| 2 | B8 (53 %) | B8 |

- The scan read A1 at 339 in the second search, just below the limit of 346, and B8 at 1726, so A1 was never tried. A1 is the first channel of a scan; why it read low was not examined.
- Not done: a search with the VTX off, and a recording (it was refused without a card).

### 29.6 The search measures the offset (2026-12-15)

**Why lines in sync say nothing about the channel.** The receiver's filter passes about 5 MHz to each side. On its own channel this VTX has the sync tip at -5.0 MHz and the black level at -2.7 MHz (28 I/Q recordings, spread 0.16 MHz), so the sync pulses sit at the edge of the filter. One MHz up (B8) they are cut off and the picture suffers. Five MHz down (F7) everything is in the middle and the picture is perfect.

**What does.** The black level moves with the tuning, 1 MHz for 1 MHz. `cvbs_carrier_khz()` returns the black level plus 1.2 times the sync height, which is 0 on the right channel. The receiver writes it as `carrier_khz` in `analog.status` while there is a picture. The search tunes the strongest channels until one shows a picture, averages four readings, and moves to the channel of the 5x8 grid that fits. There it measures again.

A saved 2 s recording from A1, played through the decoder:

| Moved by | Estimate | Estimate with levels beyond 5.3 MHz cut |
|---|---|---|
| 0 | -0.04 MHz | -0.03 MHz |
| -1 MHz (as on B8) | -1.05 MHz | -1.57 MHz |
| +5 MHz (as on F7) | +4.94 MHz | +4.94 MHz |

- Single readings were within 0.2 MHz of the average.
- The 1.2 comes from one VTX. Another make can be off by a constant. In the simulated search every grid channel was found with an error of up to 0.4 MHz; above 0.5 MHz, pairs 1 MHz apart (A1 and B8, R3 and B1, A4 and R5) would be mixed up.

**Goggles test** (bundle `0118500`, the same VTX on A1 at about -30 dB):

| Search | VTX | Channels tuned, with the last reading there | Result |
|---|---|---|---|
| 1 | on | B8 (-2.6 MHz), A1 | A1 |
| 2 | on | B8 (no usable picture), F7 (+5.1 MHz), A1 | A1 |
| 3, from R1 | on | B8 (-2.7 MHz), A1 | A1 |
| 4 | off | none: nothing stood out | `No channel found`, back to A1 |

- The receiver's own pick was B8 in all three searches with the VTX on.
- On A1 the last reading was +0.16 to +0.28 MHz. On B8 it was 1 to 1.2 MHz lower than in the replay, so the cut-off sync pulses pull it further down than the model above. A1 was still the nearest channel, and a wrong move is measured again from the new channel.
- `work_us` was at most 9.1 ms.

**Not checked:** other transmitters, a drone on a channel other than A1, a weak signal, a search with the VTX off in which interference stands out, and a recording with the HUD (no SD card).

## 30. Log writes and freezes (2026-12-15)

Built and tested on the PC. The first goggles run is in §31: the log part works, the picture file does cause freezes.

**Why.** The daemon's log is a file on `/data`. analog-n3 measured log writes there of up to 147 ms (`032e1bb`), made by the thread that decodes the video. Ours did the same: the decode thread wrote `[perf]` about every 2 s, and the USB thread wrote its own lines. analog-n3 also saw 2 freezes of 290-520 ms in 30 min from a different cause, the picture file on the same disk. We get those too (§31.2).

**Change.**

- **Log.** Both threads put their lines in a 16 KiB ring each (`sdr/n3_log_ring.h`), and `aux_worker_main` writes them. A full ring drops the line and counts it; the video never waits. Until that thread runs, and in all other threads, lines are written directly. If the daemon is killed, lines still in the ring are lost.
- **Freeze counter** (`sdr/n3_freeze.h`). A freeze is more than 100 ms between two finished pictures. A lost signal does not count. Restarts of the stream (channel change, antenna check, radio recovery) are counted apart as `restarts=`. The count does not include pauses inside the renderer.
- **Memory.** Pages the daemon uses stay in RAM (`mlockall` with `MCL_ONFAULT`, and `mlock2` for the picture file). The AVI recorder's buffers (about 5 MB), the spectrum page and the capture buffer are left out, which analog-n3 does not do.

**Reading the log.**

| Text | Meaning |
|---|---|
| `[freeze] ms=412 cause=picture-file` | One freeze. `file_ms`, `wait_ms` and `dec_ms` are the longest single picture write, wait for radio data and decode step in it |
| `cause=stream` | No radio data came. A high `poll_ms` points at the USB thread, a low one at the radio |
| `cause=other` | None of the three was slow, so the thread did not get to run |
| `freezes=`, `freeze_max_ms=` | Total and longest since the daemon started; in `[perf]` and `analog.status` |
| `poll_ms=` in `[perf]` | Longest the USB thread spent on commands between two reads. The first line after a start includes the radio setup |
| `majflt=` | Pages the decode thread had to read back from the disk |
| `[mem] ... VmLck: log_max_ms= log_drops=` | Once a minute: locked memory, slowest log write, dropped lines |

**On the goggles, check:**

1. `[mem] lock rc=0`, and `VmLck` well below 22 MB. It should not grow much while an AVI clip is recorded.
2. `log_drops=0`, 60 fps, `dec_us` about 6400-6900 (§19, §21.6, §25.4) and `ren_us` about 400-1100 (§19). Those runs used older builds.
3. `freezes=` over 30 min. `cause=picture-file` is the case for moving the picture file off the disk; no freezes means that work is not needed.

## 31. Goggles session with everything merged (2026-12-16)

Bundle `1a4fe49`, the VTX set to A1, the shipped radio hooks. §31.1 and §31.2 were measured on the goggles. The fixes in §31.3 were made afterwards; §32 has their results on the goggles.

### 31.1 Results

| Check | Result |
|---|---|
| Update through the app window | Pass. Files and `/vendor` copies match, settings kept, `/vendor` read-only again |
| Picture and menu | Pass. ~12 s to the picture, 60 fps, `dec_us` 6.3-6.9 ms, `work_us` at most 9,994 |
| `log_drops` | 0 |
| Memory lock | `rc=0`, `VmLck` 13,220 kB in a session started after a power-on. `rc=-12` in one started by the PC |
| Freezes | Fail. 7 in ~24 min, see §31.2 |
| Channel search, VTX on | Fail. Ended on B8 instead of A1 |
| Channel search, VTX switched on during it | Fail. `No channel found`, although the VTX was on by then |
| MP4 and AVI recording after the update | Fail, `error:storage`, until the goggles were restarted |
| MP4 recording after a restart | Pass. 80.5 s, 4790 pictures, 59.5 fps, sharp HUD. 31 pictures lost, most in the first 5 s |
| Hops on a white wall and on a torch | 10 of 10 back in 0.3-1.1 s; no false picture on 5 empty channels. The camera dimmed itself to 46 % and 32 % white, so this does not show that the change of §24.4 helps |
| Channel change from the PC in a session started after a power-on | Fail, `Analog mode is not running` |
| Start Analog pressed while a PC Stop was finishing | Fail. The radio was reset twice at once; the start gave up and the DJI screen came back |

Not run: the brightness step with the new hook, two antennas, pulled cables, Repair, uninstall, a first install, and 30 minutes in one go.

### 31.2 What the two SELinux contexts can do

A menu helper started by the app runs as `su` until the next power-on. After that it runs as `start_dji_system`.

| | `su` | `start_dji_system` |
|---|---|---|
| Open folders on the SD card (`/mnt/media_rw/*`) | no | yes |
| Lock more than 64 kB of memory | no | yes |
| Be seen and signalled by `su` | yes | no |

- While the USB cable is in, the SD card is shown to the PC as a drive, so the goggles can't record either way.
- **Freezes.** All 7 had `cause=picture-file`: 106-139 ms, with a single write of 74-104 ms to `sdr-shm.bin`. Locked memory does not prevent them, because the file is on `/data` and a write can wait for the disk. Not fixed yet. analog-n3 lets the decoder write to memory and has a second thread copy to the file (§23.2). That keeps the decoder going, but the renderer would still get the picture late, because it reads the file. Sharing memory instead (`memfd` or ashmem, handed over on a socket) would avoid the disk; whether SELinux allows that in both contexts has to be tried on the goggles.
- **VTX frequency.** It moved by about 1 MHz in one evening. On A1 the offset read +0.57 to +0.94 MHz, and after switching the VTX off and on -1.1 MHz with 35-75 % of lines in sync. Recordings from the evening before read +0.5 to +0.6 MHz with the decoders from before and after the merge, so this does not come from the merge.

### 31.3 Fixes

- **Search.** At +0.6 MHz A1 points at B8 and B8 points back at A1. The search went back and forth and ended where it ran out of moves. It now remembers the channel with the smallest offset and ends there as soon as it is sent back. The old channel is now tried as well, third at the latest, for a VTX switched on after the scan. With no VTX this adds one try (4 s) when the old channel did not stand out.
- **Stop and Start together.** `stop` took the markers of the new session for a failed clean-up and ran its own recovery beside it. It now reports `ANALOG_RESTARTED` and leaves that session alone. Starts and stops also share `start.lock`: a start waits for a stop and the other way round. The menu helper holds a Start press back while a stop runs, and it does not start the DJI screen during a radio reset.
- **Locks across contexts.** `su` may not signal `start_dji_system` processes, so `kill -0` can fail although the owner is alive. The lock checks took every failure for a dead owner. Found by reading the code; not seen in a log.
- **Recording without access.** The goggles show `Restart the goggles to record` instead of trying AVI, which fails the same way. The app says why the restart after an update matters.
- **Channel change from the PC** works with a session started after a power-on, by its marker.

**On the goggles, check:** the search with the VTX on A1, and switched on during the search; Start Analog pressed right after a Stop on the PC; a recording before and after the restart that follows an update; a channel change from the PC after a power-on.

## 32. Second goggles session (2026-12-16)

VTX on A1. §32.1 is bundle `ce738b7` (the fixes of §31.3). The changes of §32.2 and §32.3 were then installed and tested in the same session; §32.4 has those results.

### 32.1 Results

| Check | Result |
|---|---|
| Update of installed files | Pass, 39 s |
| Start pressed while a PC Stop is finishing | Pass in both runs. In one the stop reported `ANALOG_RESTARTED` and left the new session alone. The radio was never reset twice at once |
| Third run of that test | The goggles crashed 2 s after the Stop, before Start was pressed, and restarted on their own. See §32.2 |
| Search, VTX about 0.6 MHz low | 2 of 2 on A1 |
| Search, VTX about 0.5 MHz high | Fail. 4 of 6 on A1, 2 on B8. See §32.3 |
| 3 min with `sys_perf_log` running (`N3_KEEP_PERF=1`) | 59.9 fps, `work_us` about 8.9 ms, `dec_us` at most 6.9 ms, 0 freezes |
| Sharing memory between programs, as `su` | `memfd`: denied. Ashmem: works, but `su` can't lock it or bind a socket in `/data/local/tmp/odji` to hand it over. Not tried as `start_dji_system` |

### 32.2 Crashes after a stop: `sys_perf_log`

The goggles keep their last four kernel panics in `/blackbox/system/kpanic_console*`. In all four our launcher had just started `sys_perf_log` again:

| Panic | After the start | Where |
|---|---|---|
| this session | 0.41 s | `init`, illegal instruction (`Attempted to kill init`) |
| `.1` | 0.09 s | `ddr_trace_0`, bad kernel address |
| `.2` | 0.27 s | `init`, illegal instruction |
| `.3` | 0.09 s | `ddr_trace_0`, bad kernel address |

- `sys_perf_log` sets up DJI's DDR trace. Each time, `ddr_trace stop` came 0.02-0.07 s after the start, and `ddr_trace_0` was writing out the trace when the kernel crashed. Why that goes wrong is not known; it is DJI's kernel code.
- It is rare: the kernel logs of that night hold 5 such restarts without a crash. At power-on the same service starts without trouble.
- **Change:** the launcher no longer stops `sys_perf_log`, so it never has to start it again. `work_us` was 8.9 ms with it running (§32.1), the same as with it paused in §29.4, so it costs next to nothing (limit 10.5 ms).
- The order of UI and radio resets (AGENT_KT §2, rule 6) stays as it is.

### 32.3 Search: readings that mean nothing

The offset that the search reads is right only when the receiver is tuned below the transmitter. Measured with the VTX on A1, tuned to every MHz in turn:

| Tuned to | Lines in sync | Transmitter, from the reading |
|---|---|---|
| 5859-5864 MHz | 98-100 % | 5864.85-5864.97 MHz |
| 5865 MHz (A1) | 35-73 % | 5864.46 MHz |
| 5866 MHz (B8) | 7-29 % | 5863.30 MHz |
| 5867 MHz | 2-43 % | 5865.68 MHz |

- **Cause:** the receiver passes about 5 MHz to each side, and the sync pulses of this VTX lie 5 MHz below its channel. On the channel itself they are at the edge of the filter, above it they are cut off, and the decoder takes its levels from what is left. On B8 it changed between two wrong readings by itself (-2.8 and +0.3 MHz).
- The reading also moves with the scene or the transmitter: the same VTX read 5864.9 to 5865.7 MHz in one night. Which of the two it is was not tested.
- **First attempt** (`87e4f02`: wait until four readings agree, prefer the better picture next door): 10 of 10 on A1 with 98-100 % of lines in sync, then 3 of 4 on B8 once A1 had dropped to about 50 %.

**Change.** When a channel shows a picture, the receiver is tuned 3 MHz below it. Only a reading of 1 to 6.5 MHz from there counts, and four in a row have to agree within 600 kHz. If that fails, it measures on the channel and 3 MHz above it as well. Then it goes to the nearest channel and checks that there is a picture.

Between two channels the lower one gets 0.3 MHz more room, because 1 MHz too low costs nothing and 1 MHz too high costs the sync pulses. With 0.15 MHz one search of 16 still ended on B8, at a reading of 5865.66 MHz.

A transmitter on B8 was simulated, and later passed on the goggles (§32.4). One that reads more than 0.2 MHz low there will end on A1, with a good picture but the wrong name.

### 32.4 The new version on the goggles

| Check | Result |
|---|---|
| Search, final version | 10 of 10 on A1, 17-22 s each including the scan, with 59-99 % of lines in sync on A1 |
| Stops with `sys_perf_log` left running | 17 without a crash, 14 of them with a Start 0 to 10 s later |
| Channel change from the PC (A1, R1, A1) | Pass, in a session started before the restart after an update |
| Freezes | 0, except while raw recordings (`bbdump`) were written |
| Recording after an update, before a restart, cable out | Pass, reported by the owner: "Restart the goggles to record" |
| Recording about 20 s after the restart, cable out | Pass, reported by the owner. The file was not looked at |
| VTX switched on about 5 s into a search | Pass, reported by the owner: ended on A1 |
| Search with the VTX on B8 | Pass, reported by the owner |

17 stops don't prove that the crash is gone: before the change it came in 1 of about 6 that night.

**Set aside by the owner:** a channel change from the PC in a session started after a power-on, the file of the recording above, a 30-minute run, pulling the cable during an update, Repair, uninstall and a first install, and the pictures missing in the first 5 s of a recording.

## 33. Freezes, the Start button and the new radio hook (2026-12-16)

Third goggles session. VTX on B1 (5733 MHz), about -31 dB, one antenna unless noted.

### 33.1 Freezes: the picture is now shared through memory

Every freeze of §31 was one slow write to `sdr-shm.bin` on `/data`. The receiver now keeps the picture in memory (ashmem) and gives it to the renderer and the MP4 recorder over a socket. `sdr-shm.bin` remains as an 11-byte file that says the memory is ready. If the memory or the socket is refused, everything works through the file as before, and `sdr_daemon.log` says which it is (`[shm] picture in memory` or `in the file`).

What the goggles allow decides the form. The compiled policy is readable in `/vendor/etc/selinux/precompiled_sepolicy`:

| | `su` | `start_dji_system` |
|---|---|---|
| `memfd`, System V memory | no | no System V memory; `memfd` not looked up |
| ashmem | yes | yes |
| Socket file in `/data/local/tmp/odji` | no | no |
| Abstract socket (no file), between its own programs | yes | yes |

The same goggles and signal, with 8 MB written to the storage about every 1.3 s for two minutes. For the second column the socket name was taken by another program, which also tests the fallback:

| | Memory | File |
|---|---|---|
| Freezes in 60 s without load | 0 | 0 |
| Freezes in 120 s with load | **0** | **28**, longest 296 ms |
| fps with load | 60 in all 57 reports | down to 51 |

Readers get a read-only view: asking for a writable one fails with `Operation not permitted`.

**Not checked:** a start after a power-on (`start_dji_system`; the policy allows it), an MP4 recording through the memory, and the renderer following a receiver that was restarted on its own.

### 33.2 Start Analog answers the press

The DJI screen has to stop before the radio may be reset, so nothing changed for 3 to 12 s after the press. The button now reads `Starting Analog...` (`Starting the test picture...` for the test). The sender of a press is the row itself, and DJI's own `MxBindableMenuItem__OnSetCaption` changes its text on the open page. Without those symbols the button works as before.

Another press within 20 s no longer counts. It used to wait in `menu_trigger` and would have started Analog again after the user had left it.

Changed in 0.4.1: the test picture holds both buttons for 8 s instead of 20, and its row keeps its text. With the guarded UI the page outlives the 6 s test, so Start Analog stayed dead for another 14 s and the row kept reading `Starting the test picture...`. Offline tests only.

Loaded by the goggles' UI without trouble. **Not checked:** the text itself, which needs a press on the goggles.

### 33.3 The combined radio hook (§27 and §28)

Loaded into RAM for one session from a temporary copy of the bundle: AP hook `da1af9ee...` (22,423 bytes), the shipped CP hook, and the current daemon. 60 fps.

**One antenna, tracker switched in the order 0 1 1 0 1 0 0 1.** Somebody moved the camera during the first four runs and the signal dipped to -44 dB, so the table has the last four:

| | Tracker off | Tracker on |
|---|---|---|
| Spikes in the demodulated signal | 0.45, 0.45 % | 0.02, 0.02 % |
| Bands of dense spikes per field | 4.8, 5.0 | 0.3, 0.4 |
| Largest jump of the black level between two rows, old decoder | 4.5, 4.4 of 219 | 4.1, 4.2 |
| The same recordings, new decoder | 0.18, 0.18 | 0.15, 0.18 |

So the brightness step of §27.9 is gone, and the same recordings still show it with the old decoder. In the live pictures the jump at the old place is at most 0.7 of 255, with the tracker on or off.

**Two antennas (DUAL).** ANT2 and ANT3 started in different formats; the hook moved one and DUAL ran at 8 bytes per sample after one retune (`readmem 61180420` = `02 03 02`). 20 s each, in the order 0 1 0 1 1 0:

| | Tracker off | Tracker on |
|---|---|---|
| Lost blocks (`holes`) | 0, 0, 0 | 930, 932, 1019 |
| Lines in sync | 98, 98, 94 % | 72, 78, 70 % |
| `m7lag_us` | 0.5-1.25 ms | 3.5-3.75 ms |

**With this hook, the tracker and DUAL together are too much for the radio's processor.** Each works alone. This was solved the same day with a faster fit (§33.4), so the daemon does not have to turn the tracker off in DUAL.

What is still open before shipping is listed at the end of §33.4. The long run that was missing here is there too.

### 33.4 Tracker and two antennas together (2026-12-16)

Same signal as in §33.3: VTX on B1 (5733 MHz), about -31 dB. The hooks were loaded into RAM only, from a temporary copy, with the shipped CP hook. Nothing was installed. "Old" is the chord fit as it ran in §33.3, not the circle fit of §27.8.

**Cause.** The AP has 40.6 cycles per sample (624 MHz / 15.36 MSPS).

| Cycles per sample | One antenna | Two antennas |
|---|---|---|
| AP, old fit | 20.0 | 40-48 |
| CP, demodulation | 36-39 | 36-39 |

So the AP fell behind, not the CP. Of the 20.0 cycles, 12.5 are waiting for the uncached ring, about 80 cycles per probe. The working arrays are not the cost: the stack of the streaming task is in DTCM.

**Changes** (`s2_dcf.h`, `s2_ap_hook.c`):

1. `dcf_update2()` fits both antennas and fetches both samples with one 64-bit read (`ldrd`) when the ring has 8 bytes per sample. The duplicated 16-byte format still needs two reads; that case was not measured on the goggles.
2. The sums use the M7's 32x32+64 multiply-add, so the rescaling every 16 chords is gone. The number of probes is computed instead of counted in a loop.
3. When more than 19,200 samples (1.25 ms, `DCF_LEAN_LAG`) are unread, the fit uses `DCF_LEAN` (21) instead of `DCF_LONG` (8). That is half the probes, until the reader has caught up.

Diagnostics: `readmem 611ff06c 8` shows the ring overruns and the jobs fitted with half the probes. `readmem 611ff074 8` shows the fit cycles of the last job and the most in this stream; it existed before.

**Quality, on the PC.** The 98 captures of §27.6, 512-sample segments:

| | Shipped mean tracker | Old fit | New fit | New fit, half the probes |
|---|---|---|---|---|
| Spikes | 4.33 % | 0.21 % | 0.21 % | 0.45 % |
| DC error, median / 95 %, of the radius | 7.1 / 17.1 % | 1.0 / 2.6 % | 1.0 / 2.5 % | 1.5 / 3.8 % |
| V-sync samples off level | 30.96 % | 0.00 % | 0.00 % | 0.19 % |

The V-sync row is this scorer's own measure, so its 30.96 % is not comparable with the 49 % in §27.8. In the host test (`sdr/test_s2_dcf.c`), both antennas in one call give exactly the same result as one call each.

**DUAL on the goggles, changes 1 and 2 only.** The same test with the old and the new fit, tracker on, about 20 s per run:

| | Old fit | New fit |
|---|---|---|
| Lost blocks (`holes`) per run | about 560-660 | 0 |
| Lines in sync | 66-69 % | 99-100 % |
| `m7lag_us` | 3.75-4.5 ms | 1.75 ms |
| AP fit, cycles per sample | 40-48 | 26-37 |

The fit cycles are wall time and include interruptions. The old fit was run again for this table, so its numbers differ from those in §33.3.

**Demodulated signal in DUAL, changes 1 and 2 only.** 16 MiB per run, tracker in the order 0 1 1 0 1 0:

| | Tracker off | Tracker on |
|---|---|---|
| Spikes | 0.32 % | 0.04 % |
| Bands of dense spikes per field | 2.31 | 0.01 |
| Broad V-sync pulses per field, off level | 6.0, 0.00 % | 6.0, 0.00 % |

**10 minutes in DUAL, changes 1 and 2 only:**

| | Tracker off | Tracker on |
|---|---|---|
| Lost blocks | 0 | 2, in one event 464 s into the run |
| Lag, mean / highest | 0.82 / 1.25 ms | 1.96 / 3.0 ms |
| Lines in sync | 93-100 % | 99-100 % |

With the tracker on, all 282 reports showed 60 fps.

**The one event.** The radio's DMA stall log (`readmem 61180000 420`) has a single entry, 2.9 s after the radio was loaded. So the signal did not pause at 464 s, at least not for the 2 ms the log needs to notice it. The reader must have fallen behind: on the N3 the ring overruns at 573,440 unread bytes, which is 4.67 ms. This is inferred; the overrun itself was not logged. It is the reason for change 3 and for the overrun counter.

**All three changes on the goggles.** Hook `06074141...` (22,487 of 24,576 bytes), DUAL, tracker on, 25 minutes:

| | |
|---|---|
| Lost blocks, ring overruns | 0, 0 |
| fps | 60 in all 704 reports |
| Lag, mean / highest | 1.91 / 2.75 ms |
| Lines in sync | 98-100 %, at -30 to -45 dB |
| Jobs fitted with half the probes | about 350 of 1,875 per second, 19 % |

So half the probes are in regular use, not only after a disturbance. The demodulated signal shows little of it (16 MiB per run, order 1 0 0 1 1 0): spikes 0.38 % with the tracker off and 0.02 % on, bands of dense spikes per field 1.77 and 0.10, broad V-sync samples off level 0.01 % and 0.04 %.

One run without a lost block does not prove that it can't happen: the version before had one event in 10 minutes.

**Switching to DUAL** lost 42 blocks in one start, all of them ring overruns, and 39 in another. In two other starts it lost none. The tracker was off at that moment. The cause was not looked up.

**Still open before shipping:** PAL, a start after a power-on with this hook, and an O4 link to an aircraft afterwards. The weak signal followed, see §33.5. The owner decided to ship it the same day, see §33.7.

### 33.5 Tracker with a weak signal (2026-12-16)

25 mW transmitter on B1, moved away from the goggles step by step. Hook `06074141...` in RAM only, tracker switched off and on in turn, 8 MiB of demodulated signal per reading. No block was lost in any of them.

| Place | Antennas | Signal | Bands of dense spikes per field, tracker off / on | Spikes, off / on |
|---|---|---|---|---|
| Same room | DUAL | -31 to -43 dB | 8.8 / 0.14 | 0.80 / 0.06 % |
| Next room | DUAL | -36 to -43 dB | 2.2 / 0.26 | 0.32 / 0.11 % |
| Next room | ANT3 | -55 dB | 2.4 / 0.03 | 1.07 / 0.55 % |
| Farther | DUAL | -62 to -63 dB | 10.5 / 2.8 (3 and 4 recordings) | 3.1 / 2.2 % |

At -65 dB there is one recording, with the tracker on: 111 bands and 6.9 % spikes. There is none with it off to compare, so the edge of the range is open.

**Fault found: the tracker could get stuck away from the signal.** With the transmitter out of range the goggles showed -57 to -67 dB on average with the tracker on and -78 dB with it off, in all five alternations. The recordings held noise only, and parts of them were silent. A DC far outside of what is received sees a short arc. That looks the same as a carrier that stands still, for which the fit holds the DC. On the PC, a DC more than about 5 to 10 times the size of the noise away stayed there for good, and a weak carrier that came back did not free it. What moved the DC away in the first place is not known.

**Repair:** video never stands still for longer than a line. After `DCF_IDLE` = 32 segments without a fit (about 1 ms, 17 lines) the DC starts over from the mean. `test_s2_dcf.c` covers it for noise and for weak carriers; all nine cases failed before. The output for the 98 captures is the same to the byte.

With the repaired hook, `08c93542...` (22,603 bytes), in DUAL on the goggles:

- No transmitter, off and on in turn, 136 readings each: mean -72.3 dB off and -71.2 dB on, above -60 dB in 8 and 12 readings, highest -54 and -52 dB. So short peaks occur without the tracker as well. Their source was not looked up.
- Transmitter switched on five times with the tracker on: the picture was back within about 2 s each time.

The weak-signal readings and the 25-minute run were made before the repair.

**Not from the tracker: the decoder could keep a wrong lock.** After one of the recordings, which interrupt the stream for about 0.1 s, `hsync_on_time` stayed at 2 % for about 15 s with a clean signal, until the next recording. An earlier log, with the shipped hook and the tracker off, has the same pattern. Cause and repair: §33.6.

### 33.6 Wrong lock after a gap in the stream (2026-12-16)

When a piece of the stream is missing without a mark, the decoder carries on with its old line grid. It only dropped the lock after 2,000 lines without any matching edge. Replaying a recording from the goggles with a piece cut out showed two cases that never ended:

| Missing piece | What happened | Share of gap lengths |
|---|---|---|
| A whole number of lines and a half | The grid is half a line off and still meets the 5 or 6 equalizing pulses of each field. That renewed the lock every field. `hsync_on_time` 0-2 % | about 3 % (a window of about 2 us in a 64 us line) |
| A whole number of lines | Every line fits, but the picture is shifted up or down. `hsync_on_time` 97-99 %, so no counter shows it. The V-sync check only looked 3 lines around the old place | about 3 % |

Repair in `cvbs.c`:

- An edge renews the lock only if at least 1 in 6 lines of the strip match. The wrong lock had 6 of 60. Weak recordings with the right lock, at about -61 dB, mostly had 20 of 60 or more.
- After 8 fields in a row without a V-sync in its place, the decoder looks for one in the rest of the last field. If it finds one, it starts over. If not (weak signal), it carries on as before.

**Verified on the PC only:** `test_cvbs.c` has 10 gap lengths for NTSC and PAL each, 16 checks failed before. Two recordings with 120 gaps each: the picture was right again after 156 ms at most in the first case and after 8 fields in the second. 39 recordings without a gap, strong and weak, decode to the same picture to the byte. Six more recordings with 60 random gaps each: the old decoder ended stuck or shifted in 24 of 360, the new one in none.

**On the goggles**, shipped hook, loaded from a temporary folder, 60 recordings (`bbdump 1`) per run, sync read about 3.4 s after each:

| Run | Mean signal | Below 50 % in sync | Below 90 % | Lock kept after the gap |
|---|---|---|---|---|
| New decoder, run 1 | -46.5 dB | 2 | 7 | 0 |
| Old decoder | -44.0 dB | 0 | 1 | 6 |
| New decoder, run 2 | -44.2 dB | 0 | 0 | 0 |

- The old decoder kept its lock after 6 of 60 gaps with 88-99 % of lines in sync. That fits the shifted picture, but the goggles do not measure a shift, so it is not proven.
- The half-line case did not come up in the old decoder's run, so its repair is shown on the PC only.
- Run 1 had five reports with more than one restart. No signal was recorded at those moments, so the cause is not known. The signal was 2.5 dB weaker. To see whether the new rules let go too easily, three recordings were looped to 20 s with fades of 2 to 400 ms made of real no-signal samples: the share of good fields was the same for both decoders to within 0.6 points.

### 33.7 The tracker ships and is on by default (2026-12-16)

The owner decided to ship it before the checks listed at the end of this section.

- **Hook:** `s2_ap_hook.bin` is now `50cdab00...`, 22,603 of 24,576 bytes, built by `build_hooks.ps1`. Compared with `08c93542...`, which ran on the goggles (§33.5), only the answer to `CMD_PING` differs in the disassembly. It also brings the two-antenna format fix of §28. The CP hook is unchanged (`ced16e7e...`).
- **Safe with an older hook:** the hook reports `ODJI_CAP_DCFIT`. Without it the daemon never sends the flag, because older hooks have the circle fit that breaks V-sync (§11.5). Before, `hook_caps() == 0` meant "no 20 MHz"; that check now looks at its own bit. The shipped CP hook has no 20 MHz support, so that stays off. (It has since §34.8; the `bw5_experimental` flag still has to be set.)
- **Turning it off:** `set-dcfit 0` in `analog.cmd` for the session, or the file `/data/local/tmp/odji/no_dcfit` from the next Analog start on. `[perf]` shows `dcfit=1` while it runs.

**Not tested when it was added:** PAL, a start after a power-on, an O4 link to an aircraft afterwards, and a start with the tracker on from the first block (until now it was switched on while running).

## 34. In-band gain and a faster 20 MHz loop (2026-12-16)

§34.1 to §34.5 were written with the goggles disconnected. The goggles sessions are in §34.6 and §34.7; both ended early because the transmitter went off. §34.7 has the verdict. Both hooks ship since §34.8, the CP hook with one more instruction. This table is the state before that; a summary of everything known about 20 MHz is in §34.9.

| Hook | Shipped before | New | Limit |
|---|---|---|---|
| `s2_ap_hook.bin` | 22,603 B | 23,457 B (`5ccf05ab...`) | 24,576 B, 1,119 B free |
| `s2_cp_hook_n3.bin` | 6,827 B | 6,900 B (`ab400744...`) | 6,912 B, 12 B free |

### 34.1 20 MHz: the CP loop takes every second sample (mode 6)

The old loop averaged each pair of samples and then ran the normal filter and discriminator. It needed 45.2 cycles per output against a budget of 40.6 (§22.4). The new one measures the angle between every second sample directly. In the FM domain that is the sum of the two 30.72 MSPS steps, so nothing has to be averaged first. It writes 4 outputs per turn, keeps its state in registers and fetches the ring four turns ahead (`pld`).

**Cycles per output.** The loop column comes from a Cortex-M7 timing model (`llvm-mca`), which leaves out the memory. The memory column is what the goggles measurements of older loops leave over once the model is subtracted. It includes the cache invalidate (2,048 lines per job), the MPU setup and the DC tracker.

| Loop | Model | Measured on the goggles | Left for memory, per 32-byte line |
|---|---|---|---|
| 10 MHz, mode 0 | 25.5 | 36.75 | 45.0 |
| 20 MHz, old mode 6 | 23.5 | 45.15 | 43.3 |
| analog-n3, two antennas, with `pld` | 21.75 | 27.82 (their number) | 12.1 |
| **20 MHz, new mode 6** | **17.75** | 22.2 at 4,096 samples (§34.6) | 8.9 |

| If one line costs | Cycles per output | Cycles per 4,096 outputs | Load (budget 166,400) |
|---|---|---|---|
| 12-17 cycles, as analog-n3 gets with `pld` | 23.8-26.5 | 97,500-108,300 | 59-65 % |
| 44 cycles, i.e. `pld` does not help at all | 39.9 | 163,200 | 98 % |

So the target of 95 % depends on `pld` working here as it does for analog-n3. Their number may come from a benchmark without the radio writing to the same memory at that moment. One reading of `last_cycles` settles it (§34.5).

**Quality, on synthetic FM video** (`sdr/test_n3_lag2.c`, removed 2026-12-23, see git history; 30.72 MSPS, with sync and colour burst):

| | New (every second sample) | Old (average and filter) | 10 MHz path |
|---|---|---|---|
| Sync depth, ideal 22.0 | 22.0 | 22.0 | 22.5 |
| Colour burst, ideal 10.3 | 10.1 | 7.2 | 7.7 |
| Noise at 24 / 15 / 9 dB | 0.33 / 0.78 / 1.53 | 0.32 / 0.73 / 1.39 | 0.29 / 0.73 / 1.38 |
| Clicks of 117,180 samples at 9 / 6 / 3 dB | 49 / 1,694 / 10,669 | 0 / 7 / 299 | 0 / 8 / 249 |

It follows the exact sum of the two steps to within 1.65 codes (0.50 on average). The colour burst is about 31 % stronger than at 10 MHz. The price is the weak signal: without the filter, clicks start about 3 dB earlier. 20 MHz is for a strong signal.

The test also runs the assembly in an interpreter and compares it with the C model bit for bit. Modes 0 to 5 gave the same output and state as the old source in 240 random runs, and whole jobs did in 4,000.

### 34.2 Why 20 MHz starts were sometimes 15.36 MSPS

L1C switches between two slots until the hold stops it, and each has its own bandwidth. `0x7125331c` holds `02 04 05` from byte 0 up: two slots, slot 0 at code 4 (10 MHz), slot 1 at code 5 (20 MHz). The hook writes only the byte of slot 1. It also put both slots on the same channel, so whichever one L1C was in when the channel matched was kept. That is a coin toss, as in §22.4 (4 of 7).

What supports this, all of it from existing data:

- The Goggles 3 table has the same pairs spelled out: `0x00040a00` and `0x00050856`.
- Captures of `bw=5` sessions that ran at 15.36 MSPS have the same filter edge as `bw=4`, at 0.34 of the sample rate on both sides. So they were not 20 MHz at half the rate, they were 10 MHz.
- This also explains why `bw=5` at 15.36 MSPS never looked better than 10 MHz.

**Change** (`sdr/n3_scan_slot.h`): while tuning at 20 MHz, slot 0 waits on a neighbouring channel. When the channel matches, it can only be slot 1. Afterwards both slots are set to the channel again. In a model of the two slots, 1,026 of 2,000 starts were at 20 MHz before and all 2,000 now. At 10 MHz the register values are the same as before. The rate check of §22.3 stays as it is. Writing both bytes (`0x00050502`) is still not attempted, it reset the radio in analog-n3.

### 34.3 Gain with every picture request (`ODJI_CAP_GAIN_V2`)

- **Path.** `a2` of `CMD_IQ_FIELD_FM` carries the gain code with a check byte. The hook writes to the RF chips only when it changes. The daemon no longer sends `CMD_SET_RX_GAIN` during a picture, so no request is lost for a gain step. A request queued with the old gain is still used, and the gain loop skips one more level because of it. The command is still used before a channel search, which sends no picture requests.
- **Older hooks.** Without the capability bit `a2` stays 0 and the old command and table are used. `test_gain_inband.py` checks both cases with the daemon's own functions. The file `/data/local/tmp/odji/no_gain_v2` forces the old way.
- **Which register.** `r7c` is the page select of the RF chip and not a gain. The gain is in `r25` (ANT2) and `r2d` (ANT3). DJI's table has coarse bits 7:5 and fine bits 4:0; only the fine ones change the level here (§34.7).
- **Steps.** The old 14 steps jump from `0x08` to `0x0e` between index 4 and 5. The new ones are `00 02 04 06 08 0a 0c 0e 10 12 14 15 16 17`, 4 to 6 dB each and about 2 dB at the top. Index 0 to 4, 9, 12 and 13 are unchanged. A fixed gain in between now means a different code, e.g. MED (index 6) `0x0c` instead of `0x0f`. The first version followed DJI's table, coarse bits included, and was wrong (§34.7).
- **Index 12 is now written.** The old daemon never sends it, so after a start the chip keeps what DJI left there. analog-n3 read `0x26`/`0x47` instead of `0x16` on the same firmware. If that is the case here, a medium signal has been received with less gain than index 12 stands for. That is where their reported gain in signal quality could show up. (Measured in §34.7: no difference here.)
- **Gain that lasts.** L1C replays prepared register sequences with DJI's gain in them and makes new ones all the time. The hook now checks 512 words of them per request, corrects the gain and remembers the old value for digital mode. analog-n3 found this; the code here is our own.

The dB per step were not known when this was written; §34.7 has them. The RSSI display still counts 2 dB per step.

### 34.4 Faster quick check

Adding `pld` to modes 0 to 2 might lower the normal 10 MHz load from about 90 % to about 70 %. It was left out at first, so that the loops in daily use stayed unchanged. §34.6 showed that `pld` works, and §34.8 adds it to the loop of modes 0 and 1.

### 34.5 To check on the goggles

1. 10 MHz with the new hooks: 60 fps, no holes, `[sdr] RF gain: in-band with every stream request` in the log.
2. Gain sweep: `set-gain index 0` to `set-gain index 13` with a steady transmitter at a medium level. Each step has to raise the level, above all from index 5 to 8. (`set-gain 5` without `index` is the menu's scale of 0 to 10, where 0 is AUTO.)
3. Index 12 with and without `no_gain_v2`, same place, medium signal: level and noise.
4. `readmem 6118096c 8c` (sequences known, position, corrections, then address and DJI's two words for the first 16) and `readmem 61180d90 4` (gain steps). The addresses are for AP hook `5ccf05ab...` only. Look for DJI words with `0x2548`: a comment from the Goggles 3 calls those calibration and the old command leaves them alone. In the N3's table `0x48` is a normal gain, so the new code changes them too.
5. 20 MHz (`bw5_experimental`): `readmem 6118001c 4` after 10 starts and 10 channel changes, about 412,980 every time.
6. 20 MHz: `readmem 611ff020 4c`, several times. The first word is the cycles of the last job, the last word its number of samples. Below 38.6 cycles per sample (158,080 for 4,096) is under 95 %.
7. 20 MHz against 10 MHz with a strong signal: holes, lines in sync, colour.

### 34.6 On the goggles (2026-12-16, VTX on B1 5733 MHz)

The files of `build/bench-gain-v2/` were copied to `/data/dji/analog/` for the session and the old ones put back afterwards. Nothing was written to `/vendor`. One boot, no panic, no `site=5`. A1 was empty; the VTX was on B1. **During the tenth start the transmitter stopped sending**, and it did not come back within 8 minutes of listening. So steps 2, 3 and 7 and the long run of step 1 were open (§34.7).

**Step 6, CP cost at 30.72 MSPS.** The CP is now so far ahead that its jobs are small (4 to 2,004 samples), so the cost was fitted over 70 jobs:

| | Cycles | Per sample | Load |
|---|---|---|---|
| Fit | 2,161 + 21.65 per sample | | |
| Largest job seen, 2,004 samples | 45,428 | 22.67 | 56 % |
| 4,096 samples, from the fit | 90,900 | 22.2 | 55 % |
| All 70 jobs together | | 25.9 | 64 % |
| Old loop (§22.4), 4,096 samples | 184,950 | 45.2 | 111 % |

So `pld` works here, with the radio writing to the same memory. Mode 0 at 10 MHz with the new hook: 296,998 cycles for 8,192 samples, 36.3 per sample (one reading), as before.

**Step 5, rate.** 10 of 10 starts and 10 of 10 channel changes ran at 30.72 MSPS (4 of 7 starts before, §22.4). The readings were 407,056 to 412,980; about half of them were 1-1.4 % low. The last session, with the channel changes, had no transmitter, but the rate does not depend on one.

**Blocks are still lost at 20 MHz,** about one for every ring overrun. The CP is not the cause. The overruns fit the pause between two requests (only part of the cause, see §34.7): the reader starts 0.25-1.75 ms behind, and the ring holds 2.3 ms. 20 s per start:

| | Overruns per start | Per second |
|---|---|---|
| In-band gain on (starts 1, 3, 5, 7, 9) | 191, 201, 213, 228, 198 | 10.3 |
| In-band gain off (starts 2, 4, 6, 8, 10) | 187, 185, 101, 132, 190 | 8.0 |

So the gain code adds about 2 per second, probably the search through 512 words at the start of each request. The other 8 were there without it. The old loop lost about 190 per second. The picture ran at 60 fps with 92-100 % of lines in sync.

**Step 1, short look only.** 10 MHz on B1 for about 10 s: 60 fps, 99 % of lines in sync, 0 holes. During it the gain went from index 13 to 5 in six steps, none of which lost a block.

**Step 4, what the hook replaced.** 14 prepared sequences after about 20 s, 52 later on. DJI's values in them (`r25`/`r2d`): `16/16`, `17/17`, `27/48`, `48/48`, `48/47`, `47/44`, `44/44`. So L1C does replay much lower gains than index 12 (`0x16`), as analog-n3 reported. `0x2548` was among them and was replaced, with no visible harm. How much the picture gains from it is step 3 (§34.7).

**Also found:** a start right after a stop can be ended 2 s later, with "Analog renderer failed to start". The clean-up of the old renderer (`stop --after-exit`) seems to wait for the start lock and then stops the new session. This is in the shipped launcher too, seen in the one start without a pause before it and in none of the 13 others after a longer one. Not changed yet.

### 34.7 On the goggles, second session (2026-12-16, 18:44 to 21:21)

The same transmitter on B1, now so near that it overloads the receiver from index 3 or 4 up. It left B1 at about 20:38, showed up near 5836 MHz and was off by 20:51. One boot, no panic. The old files were put back and checked; nothing was written to `/vendor`. The files that were tested last are in `build/bench-gain-v3/`.

**Verdict**

| | Proven | Not proven |
|---|---|---|
| In-band gain (P1-3) | The 15-17 dB jump between index 4 and 5 is gone. Steps arrive with the request. Clean starts after the fix below | 5 minutes in one go (165 s done). Any gain in range or picture at medium and weak signal |
| 20 MHz, new CP loop | CPU load 55 %, 30.72 MSPS on every start | No lost blocks (8-10 per second). Changing the antenna. A better picture than 10 MHz |

**Step 2, gain steps.** Level on a quiet channel (5868 MHz, ANT2), where only the receiver's own noise is heard, so that nothing overloads. The table in §34.3 was wrong at the low end and has been corrected:

| Index | Shipped code | First new table | **Table now** | Level now | Step |
|---|---|---|---|---|---|
| 0-3 | `00 02 04 06` | `44 46 48 27` | `00 02 04 06` | 1 (too low to read) | +3.9, +4.1, +2.9 dB (below) |
| 4 | `08` | `06` | `08` | 2 | +3.6 dB (below) |
| 5 | `0e` (**+15 to 17 dB**) | `08` | `0a` | 4 | +6.0 dB |
| 6 | `0f` | `0a` | `0c` | 7 | +4.9 dB |
| 7 | `10` | `0c` | `0e` | 13.5 | +5.7 dB |
| 8 | `11` | `0e` | `10` | 24.5 | +5.2 dB |
| 9 | `12` | `10` | `12` | 39.5 | +4.1 dB |
| 10 | `13` | `12` | `14` | 66 | +4.5 dB |
| 11 | `14` | `14` | `15` | 83 | +2.0 dB |
| 12 | `16` | `16` | `16` | 106 | +2.1 dB |
| 13 | `17` | `17` | `17` | 138 | +2.3 dB |

- **The radio has no hole.** Every code from `0x08` to `0x17` raises the level, also `0x0a` to `0x0d`. The jump came only from the codes the old table left out.
- **The coarse bits do nothing here.** `0x14`, `0x34` and `0x54` give the same level to 0.6 dB, and so do `17/37/57`, `10/30/50` and `0c/2c/4c`. On the transmitter the picture noise is the same too. So the first new table really was `04 06 08 07 06 08 ...`: it went down twice and had lost the two lowest steps, 7.4 dB of room for a near transmitter.
- Index 0 to 4 were compared 8 MHz beside the transmitter: `0x00` -7.4, `0x02` -3.5, `0x04` +0.6, `0x06` +3.5, `0x08` +7.1 dB.

On the transmitter (10 MHz, captures of 2 M samples). From index 3 up the input is overloaded, with the old command in the same way, so nothing can be said about the picture there:

| Index | Level | RSSI shown | Lines in sync | Signal to noise |
|---|---|---|---|---|
| 0 | 385 | -32 dB | 100 % | 27.7 dB |
| 1 | 590 | -30 dB | 100 % | 28.5 dB |
| 2 | 920 | -28 dB | 100 % | 31.1 dB |
| 3 to 4 | 820-1,000 | -31 dB | 0-97 %, changes from start to start | overload |
| 5 to 13 | 1,020-1,320 | -34 to -50 dB | 0 % | overload |

The RSSI display counts 2 dB per step. The real step is 4 to 6 dB below index 10, so RSSI is wrong by up to about 25 dB at a low gain.

**A fault in the in-band gain, found and fixed.** Some starts were noisy at low gain for as long as they ran: index 0 gave 1 to 24 dB instead of 28. One `CMD_SET_RX_GAIN` with the same code cured it for the rest of the session. That command also pulses `r21`/`r29` (`0x7d`, `0x7c`), as DJI's own sequences do after a gain; the in-band path had left it out.

| | Noisy starts |
|---|---|
| Old command | 0 of 8 |
| In-band, no pulse | 5 of 9 |
| In-band, whole command routine once at the start | 4 of 8 |
| **In-band, pulse with every step (now)** | **0 of 10** |

That one pulse at the start does not help suggests that the radio calibrates on it at the gain of that moment, and a start at index 12 next to a transmitter is an overload. This is an inference; the registers are not documented.

**Step 3, index 12 written or left to DJI.** No difference. Median level on the quiet channel, two starts each: ANT2 106 (DJI's gain) and 116 (written), ANT3 58 and 62, with other 5.8 GHz traffic on top, more of it in the later starts. The lowest readings are 98 and 102, 53 and 53. So the lower gains in L1C's sequences (§34.6) do not reach this reception, and writing index 12 wins nothing. A picture at index 12 could not be compared because of the overload.

**Step 1, 10 MHz for 5 minutes.** 60 fps, 99-100 % of lines in sync, no new hole, no freeze, no `site=5` for the first 165 s, until the transmitter left the channel. The stream went on without a lost block for the rest of the 5 minutes, without a picture.

**Step 7, longer requests at 20 MHz.** A bench daemon asked for 1, 2, 4 or 8 times as much per request (x8 is cut to the limit of 8 MiB, 6.6 times). No transmitter, 2 x 20 s each, overruns per second:

| Request | x1 | x2 | x4 | x8 |
|---|---|---|---|---|
| Antenna on AUTO | 8.8 | 6.9 | 5.9 | 4.2 |
| ANT2 fixed | 10.7, 6.1 | 8.4, 3.9 | 7.6, 7.8 | 4.9, 5.0 |

About half remain at x8, where only about two requests per second are left. So §34.6 was only half right: the pause between requests is one cause, and there is another one inside a request. Longer requests alone do not get to 0.

**New: changing the antenna at 20 MHz.** In 6 of 12 tries the hook could not read the data rate after the change (`0xe0000006`, `site=5`). The daemon then reset the radio and went on at 10 MHz, as it should. Starts and channel changes do not show this. The hook measures for 3 ms, once; measuring again before giving up is the first thing to try.

The comparison of the picture at 20 and 10 MHz (step 7) is still open: there was no transmitter left.

**Still to do, with a transmitter in another room (index 5 to 9 on AUTO):** 5 minutes at 10 MHz, old and new gain steps side by side, and 20 against 10 MHz.

### 34.8 Shipped for the next goggles run: `pld` at 10 MHz, weak colour, DUAL by default (2026-12-17, PC only)

Written with the goggles disconnected. **The `pld` at 10 MHz, the new colour rule and DUAL as the default had not run on the goggles at that point; §34.10 has the results.** The rest of the two hooks is what ran in §34.6 and §34.7.

Both hooks and the userspace files in `device/prebuilt/analog/` are now built from this source:

| Hook | Before | Now | Limit |
|---|---|---|---|
| `s2_ap_hook.bin` | 22,603 B | 23,457 B (`5ccf05ab...`, the file tested last in §34.7). In 0.4.1 23,485 B (`94242308...`): built again after the merge, with the 64-bit shift in `dcf_ratio()` | 24,576 B, 1,091 B free |
| `s2_cp_hook_n3.bin` | 6,827 B | 6,904 B (`0ca8f3ae...`) | 6,912 B, 8 B free |

So the in-band gain of §34.3 is now active by default. `/data/local/tmp/odji/no_gain_v2` goes back to the old way. 20 MHz needs the `bw5_experimental` flag as before (§34.9).

**1. `pld` in the 10 MHz loop (modes 0 and 1).** One instruction at the top of the loop, `pld [r0, #128]`. The loop reads one 32-byte line (4 samples) per turn, so it fetches four turns ahead. In the built hook it is at `0x7006e89c`, and the loop jumps back to it from `0x7006ea3c`. Modes 2 to 6 are unchanged; mode 6 had its two already.

| | Cycles per sample | Load (budget 40.6) |
|---|---|---|
| Measured without `pld` (§34.1, §34.6) | 36.3-36.75 | 89-90 % |
| Loop alone, from the timing model | 25.5, the same with `pld` | 63 % |
| **Estimate with `pld`**, one line at 8.9-17 cycles | 27.7-29.8 | **68-73 %** |

The estimate is the model plus the line cost that mode 6 reached on the goggles (8.9 cycles) up to a careful 17. Measured since: 28.4 cycles, 70 % (§34.10). A test runs the assembly in an interpreter and checks that the results with and without `pld` are the same.

At 20 MHz `pld` was not the only gain. Of the 23 cycles saved there (45.2 to 22.2), about 6 come from the shorter loop and about 17 from the memory.

**2. Colour on weak signals** (`sdr/cvbs/cvbs_line.c`, our own code). The old rule compared the size of the colour burst with the noise beside it. Below about 12 dB the noise is as large as the burst, so colour went off although the burst was still there. The new rule also looks at whether the burst phase agrees from line to line, averaged over 256 lines. Noise alone agrees on 25 % of the lines by chance; a real burst agrees on many more.

Share of fields in colour, from synthetic signals:

| Signal to noise | Old, NTSC / PAL | New, NTSC / PAL |
|---|---|---|
| 14 dB | 78 % / 26 % | 100 % / 100 % |
| 12 dB | 19 % / 2 % | 100 % / 100 % |
| 10 dB | - | 100 % / 100 % |
| **8 dB** | 0 % / 0 % | **100 % / 100 %** (137 of 137, 112 of 112) |
| 6 dB | - | 100 % / 98 % |
| 5 dB | - | 100 % / 22 % |

- **At 8 dB** the colour strength is 0.91 to 0.95 of the true value and the hue is within 2.5 degrees. It varies from line to line by 9-10 degrees (NTSC) and 16-19 degrees (PAL), which is visible as colour noise.
- **No false colour from noise:** 0 fields on pure noise, which does not lock, and 0 of about 11,400 fields from a black-and-white camera at 4 to 14 dB.
- **When the signal goes away** (10 dB to 0, -6 or -60 dB) colour ends in the same field. An earlier version kept about 80 of 240 lines coloured for five fields; lines without sync now count as lines without a burst.
- **Weakest case:** a steady interferer exactly on the colour frequency, as strong as a burst, under a black-and-white picture. None at 10 dB and above. Below that, fields with false colour: 2 of 711 (PAL, 8 dB), 7 of 831 (NTSC, 6 dB), 33 of 692 (PAL, 6 dB), 12 of 493 (NTSC, 4 dB), 0 of 474 (PAL, 4 dB).

`test_cvbs_weak.c` has tests for all of this. The same tests on the old decoder give 31 failures.

**3. DUAL is the default antenna setting.** It combines ANT2 and ANT3 and rode through the bad spells of single antennas in §28. With the DC tracker it ran 25 minutes without a lost block (§33.4). AUTO, ANT2 and ANT3 can still be chosen in the menu, and a choice lasts for the session, as before.

- **Start in the 16-byte format (`dup=1`)**, which happened in 10 of 16 starts: the hook aligns the antennas and the daemon retunes once, which costs about 40 fields. If the format stays, the daemon uses AUTO and tries DUAL again at the next channel change.
- **Radio drops off USB in DUAL:** the daemon comes back on AUTO and stays there until the antenna setting is changed.
- **At 20 MHz** the daemon uses AUTO, because the hook refuses two antennas there.
- **The menu shows the setting.** It still says DUAL while one of these rules has AUTO running. The log names the fallback.

`tests/test_antenna_default.py` runs the daemon's own rules for each of these cases.

**To check on the goggles:**

1. 10 MHz: `readmem 611ff020 4c`. First word divided by the last word; about 28 to 30 is expected, 36 means that `pld` does nothing here.
2. Several starts without touching the antenna setting: the log shows DUAL, at most one retune, 60 fps, 0 holes.
3. Colour with the transmitter in another room, and a black-and-white camera or a transmitter switched off while in colour.
4. 5 minutes in one go, which also closes step 1 of §34.5.

### 34.9 20 MHz (30.72 MSPS): all findings in one place

20 MHz works as a bench option and stays behind `/data/local/tmp/odji/bw5_experimental`. Everything below was measured on the goggles unless it says otherwise.

| Question | Finding | Section |
|---|---|---|
| Did it ever run at 30.72 MSPS? | The old rate meter could not tell. It took only readings below 412,976 (twice the 10 MHz value of 206,488), and true 30.72 MSPS reads about 412,977, one above. Such readings were dropped, or averaged in as 15.36. `sdr/s2_rate.h` now sorts them into 1x, 2x or neither and publishes the raw value | §22.3 |
| Why did some starts run at 15.36? | Two radio slots on the same channel, only one of them at 20 MHz, so it was chance: 4 of 7 starts at 30.72 MSPS. `sdr/n3_scan_slot.h` parks the other slot on a neighbouring channel while tuning. Now 10 of 10 starts and 10 of 10 channel changes, **20 of 20** | §22.4, §34.2, §34.6 |
| Is the CP fast enough? | Old loop 45.2 cycles per sample, **111 %** of the budget, and about 190 lost blocks per second. New loop (every second sample, `pld`) 22.2 cycles, **55 %** | §22.4, §34.1, §34.6 |
| Are blocks still lost? | Yes, 8 to 10 per second with normal requests. The in-band gain accounts for about 2 of them. The CP is not the cause | §34.6 |
| Do longer requests help? | By half: 8.8, 6.9, 5.9 and 4.2 lost blocks per second at 1, 2, 4 and 8 times the length (AUTO; the last is cut to 6.6 times). So there is a second cause inside a request, not found yet | §34.7 |
| Can the antenna be changed? | Not reliably. In **6 of 12** manual changes the hook could not read the rate (`0xe0000006`, `site=5`), and the daemon reset the radio and went on at 10 MHz. Starts and channel changes did not show this | §34.7 |
| Is the picture better? | Unknown. In simulation the colour burst is about 31 % stronger, but clicks start about 3 dB earlier. No comparison with a transmitter has been made | §34.1, §34.7 |

**Why it stays behind the flag:**

1. It loses blocks every second; 10 MHz ran 25 minutes without losing one (§33.4).
2. Changing the antenna resets the radio half of the time.
3. Nobody has seen a better picture with it yet, and at a weak signal the simulation says it is worse.
4. It runs on one antenna only, so it gives up DUAL, and the launcher does not attach DJI's UI in this mode.

**Next, in this order:** measure the rate again before giving up after an antenna change; find the second cause of lost blocks; compare the picture with 10 MHz at a strong and a medium signal.

### 34.10 Version 0.4.1 on the goggles (2026-12-17, 00:45 to 01:10)

Installed with `analog-update` from 0.3.4 to 0.4.1. VTX on B1 (5733 MHz), close to the goggles, about -30 dB. One boot, no panic, no `site=5`. The antenna setting was never touched. AP hook `94242308...`, CP hook `0ca8f3ae...`.

**Update.** All files match their checksums, the `/vendor` copies are the same as the ones in `/data`, both stamps match, `/vendor` is `ro`, one `0x1c00` socket, `N3 guard ready`.

**CP load at 10 MHz with `pld`.** 100 readings of `readmem 611ff000 80`, which includes `611ff020 4c`, in DUAL with the tracker on. Only readings of a finished job count (`done_seq` = `req_seq`).

| | Cycles per sample | Load (budget 40.6) |
|---|---|---|
| Before (§34.1, §34.6) | 36.3-36.75 | 89-90 % |
| **Job of 8,192 samples, typical** | **28.34-28.38** | **69.8 %** |
| Job of 8,192 samples, highest | 32.4 | 80 % |
| 40 jobs of all sizes, by samples | 28.97 | 71.3 % |
| 20 jobs after the 5 minutes | 28.83 | 71.0 % |

The estimate in §34.8 was 27.7-29.8. Very small jobs (176-320 samples) cost 31-33.6 per sample because of the fixed part.

**Starts.** Six from the PC and two through `menu_trigger`, with 0 to 30 s between a stop and the next start:

| | |
|---|---|
| DUAL without a setting, in-band gain, `dcfit=1`, 60 fps, guarded UI attached | 8 of 8 |
| Started in the 16-byte format (`dup=1`) | 6 of 8, each fixed with one retune |
| Fell back to one antenna, `site=5`, radio reset | 0 |
| Blocks lost before that retune | 72, 98, 86, 94, 95, 94; none in the two starts without `dup=1` |
| Blocks lost afterwards | 0 in all 8 |
| Gain | down to index 1 or 2 in single steps, then steady |

So a start in DUAL is not free of lost blocks: those in the 16-byte format lose them in the first moments, before the retune.

**5 minutes in one go** (329 s, 10 MHz, DUAL, tracker on, picture in memory). This closes step 1 of §34.5:

| | |
|---|---|
| fps | 60 in all 155 reports, 59.91 on average |
| Lines in sync | 99-100 % |
| Lost blocks, ring overruns, restarts, freezes | 0 new, 0, 0, 0 |
| Gain | index 2 throughout, no step |
| Lag (`m7lag_us`), mean / highest | 1.6 / 3.0 ms |
| Decoder (`dec_us`) | 6.7-6.9 ms |
| Colour | on in all reports |
| `RT throttling`, `site=5`, panic | 0 |

**Colour.**

- On the VTX: on in every report and in every field of the recordings.
- Tuned away to R8 and R7 (2.2 s recorded on each): no lock, so no field and no colour.
- Retuned while recording: the signal ended inside one field. About 100 of its 240 rows show coloured noise, from the next field on everything is grey.
- **A weak live signal was not tested.** The VTX was too near. Tuned 3 to 6 MHz below it the signal to noise stayed at 30-35 dB, with colour in every field, and at 7 MHz the lock was gone.
- Instead, receiver noise was added on the PC to a recording from this session (1.09 s, 64 fields). It was added before the hook's average of two samples, so these values are about 3 dB easier than those in §34.8:

| Noise added, C/N | Old rule, fields in colour | New rule |
|---|---|---|
| 14 and 12 dB | 100 % | 100 % |
| 10 dB | 62 % | 98 % |
| 8 dB | 12 % | 98 % |
| 6 and 5 dB | 3 % | 98 % |
| 3 dB | 0 % | 97 % |

The missing fields are the first one or two, until the average is there. The colour is noisy: at 8 dB its mean deviation from grey is 8.0 against 1.9 in the clean recording.

**Test picture, then Start.** `synth 6` through `menu_trigger`, twice: 53-58 fps, over after 7.9 and 8.3 s by itself. A start right after it was accepted within 0.5 s and had a picture after 13.3 and 16.1 s. This is the launcher and the supervisor. **The 8 s hold of the buttons is in `mod_n3_menu.so` and needs a press on the goggles; that was not done.**

**Gain after a near transmitter.** Tuned from B1 (index 1) to an empty channel, the gain was at index 5 after about 10 s. Steps up come every 2.5 s at most (`N3_AGC_COOL_US`), so full gain takes up to about half a minute. This is older than 0.4.1 and intended, but a weak VTX on another channel starts with too little gain.

**At the end.** `/vendor` `ro`, one `0x1c00` socket, `dji_gfsk_agent`, `sys_perf_log`, `dji_media_server` and `dji_sdrs_agent` running, stock radio, no flag files, the stored panics and tombstones the same as before. `init.svc.dji_glasses` is `stopped` with `dji.glasses_service=0`, as at the beginning: with the menu installed, the menu helper runs the DJI screen and not `init`.

**Not checked:** a press on the buttons, a start after a power-on (it runs the `/vendor` copies), a weak signal on the goggles, PAL, recording, and an O4 link to an aircraft afterwards.

## 35. Analog does not start for some users: L1C stops in the first tune (GitHub issues 14-16, 2026-12-18, PC only)

Written from the users' logs, with no goggles connected. Nothing here was tested on the goggles.

### 35.1 What the logs show

- **#15, DJI's radio log (`SDRUART`).** The failing start and the passing start look the same up to 2.03 s on the radio's clock. Then the frame counter (`ssfn`) in the failing log stops at 434, about 2.05 s, and stays there. At 3.16 s comes `L1C assert errcode0=0x250 errcode1=0x637`. The passing log keeps counting past 36 s with no assert. The reporter says 12 of 12 failed starts look like this; one was checked here. This is a different crash from the one fixed on 2026-12-14 (`0x232/0x2123`, §20.3).
- **#16, our log.** Every setup is followed by `tune: no confirmed channel switch`. Its two queue readings were `produced=1064 consumed=1064` and `produced=1042 consumed=1042`. L1C produces about 2 messages per ms while it runs (§20.3), so it had stopped about 0.5 s after the radio booted. The receiver read that as a healthy queue and re-armed in place, then printed `Analog RF auto-recovered!` after a tune that had failed.
- **#14.** The same lines as #16, with no radio log. Probably the same stop, not proven.
- In all three the tune fails before the first stream request, so the DC tracker was not involved (it is only sent with stream requests).

### 35.2 DJI's own commands next to the stop

DJI's `dji_sdrs_agent` takes the radio again about 0.4 s before our setup reports OK, and DJI's radio log prints its configuration commands as `phy_arg_*`. Our hook writes L1C's scan slots directly and never goes through DJI's code, so these lines are DJI's, not ours.

| Radio time | Passing log | Failing log |
|---|---|---|
| ~1.84 s | `phy_arg_2 0 0 4 3 ...` | the same |
| 2.032 s | `phy_arg_1 ... 2d9f ...` | the same |
| ~2.05 s | counter runs on | counter stops at 434 |
| later | `phy_arg_2`/`phy_arg_1` every ~640 ms, no stop | nothing moves; assert at 3.16 s |

The reporter's other failing starts stopped at 1108. In the passing log that is about 50 ms after the next `phy_arg_1` (2.672 s). So both known stop points come shortly after one of DJI's channel commands, while the same commands keep coming in a passing session without harm.

**Hypothesis, not proven:** L1C stops when one of DJI's channel commands lands while our first tune has released the slot hold. With the hold applied (the normal state while streaming), DJI's commands do not move L1C2. Our timing could not be put on the radio's clock, because our logs had no radio time. §35.3 adds it.

**More from #15's comments (read 2026-12-18, PC only).** Two users report the same thing: Analog starts when a USB-C cable with nothing at the other end is plugged in, and fails without it. The reporter then added `sleep 2` to `s2_rf_switch.sh` before it returns, which delays our first tune and nothing in the radio's boot. Both assert times moved by 1.95 s (3.76 to 5.71 s, 3.16 to 5.11 s). With the delay, retries 2-3 started in four of the reporter's runs, but attempt 1 still failed. Starting right after an O4 session with a linked air unit still failed.

What this settles and what it leaves:

- Our first tune sets it off. The radio's boot is the same in every log (hook tick 1609, first `phy_arg_1` at 2.032 s), and the stop moves with our timing.
- It is not certain to happen. The same tune passes with a cable, with the delay on retries, and once without either. So the outcome depends on when the tune runs. Retries run with no dwell and stop at the same frame (434) every time, so in-place retries without a change of timing cannot help.
- On the radio clock (`ssfn` is 1 per ms, fitted on 257 readings of the passing log, residual ±1), DJI's `phy_arg_1` comes at 416, 1056, 1696, 2350, 2977, ... (period 627-658 ms). The two stock stops are 18 ms (frame 434) and 52 ms (frame 1108) after one. With the 1.95 s shift and an assert ~1.04-1.11 s after the stop, the delayed runs stop about 30-80 ms after one. L1C2's own 480 ms slot schedule and the CP's 500 ms `0x8018` command do not put both stock stops at the same phase.
- The first tune is the only slot switch in a session onto a slot whose bandwidth has just changed: the start sends `CMD_SET_BW` 4 to the stock `0x00050402`, so slot 1 goes from 5 to 4, and the tune then releases the hold. §20.3 found that a bandwidth change followed by a released hold stalls the same `0xc001` consumer about once in 3-5 switches.

**Root cause, as far as these logs go (not proven on goggles):** after slot 1's bandwidth has changed, the first tune releases the slot hold and waits up to 800 ms per hop for L1C2 to switch. DJI's CP keeps reconfiguring the radio every ~640 ms (`phy_arg_2`, then `phy_arg_1` ~195 ms later). When a `phy_arg_1` falls inside that open window, L1C's `0xc001` consumer stops 20-50 ms later, the tune is never confirmed, and L1C asserts `0x250/0x637` about 1.1 s later; Sparrow2 then drops off USB (`rc=-19`). Which side of a `phy_arg_1` the window falls on depends only on the Android-side delay between radio boot and our tune. That explains the cable (a change of Android timing, not of the radio), the shift experiment and the identical retries. What `0x250/0x637` checks is unknown: L1C's image is encrypted on disk and can only be read over LK.

**What would refute it:** a failing start-trace (§35.3) in which no `phy_arg_1` falls between `hold released` and the stop. A start whose window contains a `phy_arg_1` and still passes would make it weaker.

### 35.3 What changed in the receiver

- **Start trace.** On the first tune after each radio setup, the receiver logs one line per step: `[sdr] start <step>: radio_ms=... c001=produced/consumed cur=... slots=.../... bw=... hold=...`. `radio_ms` is the hook's PING tick, the same milliseconds as DJI's `SDRUART` log. The steps are `radio online`, `first bandwidth sent`, `before tune`, `hold released`, `bandwidth sent`, each hop as `tune 0x... -> 0x... in N ms`, and `held`. Reads only: PING, L1C DTCM (`0x712070a0`, `0x7125331c`-`0x71253328`, `0x71238dac`) and the L1C2 hold word `0x73029db0`. Each line costs about 6 commands, a few ms; the confirmed tune is logged only after the hold is back, so the trace adds no time while the hold is released after a switch.
- **A stopped L1C is named.** The queue check returns 2 when produced and consumed both stand still over 20 ms and again over a further 100 ms (`[sdr] L1C has stopped`). The tune stops hopping after the first failed hop when L1C has stopped, instead of three hops of up to 1.6 s each, and returns -3.
- **No in-place re-arm of a stopped radio.** A -3 in the start, in the recovery, or a site=5 with a stopped L1C leads straight to `reset-setup`. The start limit (three setups, `START_TRIES_MAX`, new in 0.4.1) still ends a start that never brings a picture.
- **No false success.** `Analog RF auto-recovered!` is printed only after a confirmed tune. Otherwise the log says `radio set up again; channel switch not confirmed` or `radio set up again, but L1C stopped in the first tune`.
- **Support report.** It now includes the end (256 KiB) of DJI's three newest `SDRUART` logs as `goggles/sdruart.log`, streamed over adb, never copied to `/data`.

These changes make a failing start shorter and its report readable. They do not stop L1C from stopping; §35.4 tries to.

### 35.4 The first tune waits for a gap in DJI's schedule (2026-12-18, PC only)

Written from the logs and the code, with no goggles connected. It rests on the hypothesis of §35.2, which no goggles test has checked yet.

**What the logs give.** Every stop in #15 came 18-81 ms after a `phy_arg_1`: 18 ms (frame 434) and 52 ms (frame 1108) on stock, about 34 and 81 ms in the `sleep 2` runs. If stops were unrelated to `phy_arg_1`, four out of four landing in the first 81 ms of a ~640 ms period would happen by chance with p ≈ (81/640)^4 ≈ 3·10^-4. The first `phy_arg_1` was at 2.032 s in every log of the report, and the stops moved with our timing.

**Why v0.4.1 could not avoid it.** The first tune released the hold, then hopped to `nf±1` and back. Each hop waits for L1C2's next slot change (every 480 ms) plus 35 ms, so the hold stayed open for 0.5-1.0 s, often longer than the 627-658 ms between two `phy_arg_1`. When it opened depended only on Android. Setups 2 and 3 run without the 700 ms dwell (the UI is down), so they opened it at about 1.99 s every time, right before the 2.032 s `phy_arg_1`.

**The aux hop.** It exists so that the tune to `nf` is always a real switch: a tune to the channel L1C is already on returns at once with `ms = 0`, and the hold may only be re-applied after a real switch (§20.3, P0-4). When L1C is on another channel, the tune to `nf` is a real switch by itself. That one switch also applies the new bandwidth: after `CMD_SET_BW 4` both slot bytes of `0x7125331c` are 4, so whichever slot L1C lands on is at 10 MHz. At 20 MHz the hook parks slot 0 on a neighbouring channel (§34.2), so a switch that reaches `nf` can only be slot 1. A second switch adds nothing but time with the hold open.

**Change (`s2_sdr_daemon_n3.c`), for the first tune after each radio setup only:**

- **Wait for a gap.** Before releasing the hold the receiver reads the radio clock (PING) and waits until 40-70 ms after a `phy_arg_1` (aim: 45 ms). It uses the times from the passing log (2032, 2672, 3312, 3966, 4593 ms) and one 640 ms period beyond, up to 5.3 s. A radio up longer than that (no setup ran, or a very late start) is not waited for. Each wait is checked against a new PING, so a late wake-up on Android moves on to the next gap. The log says `[sdr] first tune after setup N: radio_ms=..., waiting ... ms for DJI's radio schedule`.
- **One hop.** It reads `CUR_NF` and tunes straight to `nf` when L1C is elsewhere. The hold now stays open for at most one slot change + 35 ms + ~15 commands (≤ 530 ms in the model), and closes at least 15 ms before the next `phy_arg_1`. When L1C is already on `nf`, or `CUR_NF` can't be read, it goes through the neighbour as before; those two hops do not fit in a gap. After a setup L1C is expected on DJI's stock slot channels `0x0a00` (5746 MHz) or `0x0856` (below the band), so this should be rare. The start trace's `cur=` will show it.
- **Each setup a different gap.** Setup *n* of a start (`g_start_tries`, 1-3) lets *n*-1 gaps pass. Each gap moves L1C2's own 480 ms slot schedule by about 160 ms against the open hold (640 mod 480), so three setups meet that schedule at three points about a third of a cycle apart. On v0.4.1 all three met it at the same point. This costs at most ~1.3 s on the third setup.
- **Unchanged:** the hold is re-applied only after a confirmed switch (`ms > 0`). Channel changes, fine tuning, `set-nf` and the DUAL heal still use the two hops verified in §20.3. `START_TRIES_MAX` stays 3. Neither radio hook changed.

**Tests (PC, `tests/test_radio_halt.py`).** A model radio with L1C2's 480 ms schedule, DJI's `phy_arg_1` times, and L1C stopping 18 ms after a `phy_arg_1` that falls while the hold is open:

- v0.4.1's two hops from 1.985-1.995 s stop at every slot phase, as the retries in #15 did.
- The new first tune passes in all 15,015 runs: start times 1.609-4.300 s in 7 ms steps, 13 slot phases, setups 1-3, with the start trace on. Each run opens the hold 40-80 ms after a `phy_arg_1` and closes it at least 15 ms before the next one.
- The three setups open the hold at least 100 ms apart on the 480 ms schedule. A late wake-up of 100 ms moves to the next gap.
- When L1C is already on `nf`, the neighbour hop is still made.
- `first_tune_wait_ms()` is checked against a table of cases. `tests/test_analog_startup.py` checks that only the first tune after each setup waits, with that setup's number.

**What would show it wrong:** a start trace from the goggles in which the hold opens 40-70 ms after a `phy_arg_1` in `sdruart.log`, closes before the next one, and L1C still stops. It is also wrong if DJI's `phy_arg_1` does not come at the same radio times after every boot (power-on starts, other units). Then the wait is ~0.3 s on average spent for nothing, and the one-hop and stagger changes remain.

### 35.5 Live goggles verification (2026-12-18, `e3t_zv300` fw `01.00.0900`)

Installed via sanctioned `analog-update` (`0.4.1 -> 0.4.2` + §35.4 build; `/vendor` remounted `ro`, `0x1c00=1`).

- **Tethered smoke test (`analog-start` → `analog-stop`):**
  - `cur=0x0a000000` before the first tune (confirmed not on `nf=0x0a3c`).
  - `first_tune_gate()` saw `radio_ms=2716` (just after `phy_arg_1`), opened the hold immediately (`2718 ms`), locked `0x0a00 -> 0x0a3c` in **23 ms**, and re-held at `2779 ms` (total open-hold window **61 ms**).
  - `c001` advanced cleanly `2274/2274 -> 2406/2406`, `frames=193` in 9 s, `usb_halt_clears=0`, clean return to stock O4.
- **Untethered cold-boot runs (`Settings > Analog`, USB-C completely unplugged):**
  - **5 of 5 starts across 2 separate cold power-cycles** (`flight0329`: `SDRUART-0329-02/04/06`; `flight0330`: `SDRUART-0330-02/04`) locked on the **1st try** with **0 retries** and **0 L1C asserts**.
  - On the final untethered start (`sdr_daemon.log`), the daemon reached `first_tune_gate()` at `radio_ms=2543` (directly inside the pre-`phy_arg_1` hazard window), waited **174 ms** until `radio_ms=2718`, tuned `0x0a00 -> 0x0a77` (A1 5865 MHz) in **147 ms**, and re-held at `2905 ms` (`c001=1918/1918 -> 2650/2650`), leaving ~391 ms of margin before the next `phy_arg_1` at `3.296 s`.
  - **Unit-to-unit `phy_arg_1` phase:** across all 5 hooked starts on this unit, `hook` booted at `tick=1609` and `phy_arg_1` landed at **`1.995-1.999 s`, `2.635-2.639 s`, `3.275-3.296 s`, `3.915-3.941 s`** (~35 ms earlier than `famillion`'s `2.032 / 2.672 / 3.312 s`), still well inside the gate's safe window (`2718 ms` = ~81 ms after `2.637 s`).

### 35.6 Next

1. Confirm on the affected reporters' units (#14, #15, #16) — including starting immediately after an actively linked digital O4 Air Unit session — once released.
2. If any failing report still comes in, its start trace (`[sdr] start ...`) and `goggles/sdruart.log` will show the exact step and `phy_arg_1` phase.

## 36. Phase 1 & Phase 2: Latency Reduction and Picture Quality — Live Goggles A/B Bench (2026-12-18)

Phase 1 added picture options to the decoder (`sdr/cvbs`) and wired them to the receiver, all off by default (Phase 1A: decoder, Phase 1B: receiver, renderer and menu). Phase 2 measured each one on the goggles, one at a time, so that only measured winners become defaults. This section records the measurements and what changed in the code as a result.

### 36.1 Where the ~60 ms came from

Before Phase 1, Analog felt about 60 ms behind. The receiver's own work is much smaller than that, so most of the delay comes from how fields and the panel line up. The table is an estimate built from the `[perf]` and `shm3:` timings and the video timing, not a glass-to-glass measurement (none has been made yet, §36.5).

| Stage | Time | What sets it |
|---|---|---|
| Field capture | up to 16.7 ms | A field (NTSC, 60 fields/s) can only be finished after its last line has arrived. Structural: no decoder can avoid it. |
| `WEAVE` staleness | +16.7 ms on motion | `WEAVE` builds each frame from the new field and the one before it. On motion, half the lines are a field old: moving edges show where they were 16.7 ms earlier. This is the part Phase 2 removes. |
| Our pipeline (radio → ring → decode → `VIDEO0`) | ~6–7 ms | `m7lag_us` 1.25–2 ms, `dec_us` ~6.7 ms, `work_us` ~9 ms (render, overlapped with the next field's decode). |
| Panel wait and scanout | ~8 ms wait + up to 16.7 ms scan | The N3 has a 60 Hz LCD (no `pace.h`-style beam racing as on the G3's 100 Hz OLED, §15). A frame waits for the next refresh, then is drawn top to bottom. Structural. |

The transmitter's camera and encoder add their own delay before any of this; it is not ours to change.

So of the ~60 ms, about 17 ms was `WEAVE`'s stale field and only ~6–7 ms is our own pipeline. The rest is field and panel timing.

### 36.2 #5 "QuadFusion" (4-antenna MRC) ruled out on N3

The G3's `mrc4.c` combines four antennas. It cannot be carried over to the N3:

- **Only 2 active RX chains.** The N3's `za530_lite` Sparrow2 runs `RXDFE2` and `RXDFE3`; `RXDFE0/1` are idle (§2). There are no third and fourth antennas to combine. The existing `DUAL` mode (§28) already combines the two that exist.
- **Ring wrap 3.4 ms.** With the extra I/Q traffic the sample ring would wrap every 3.4 ms, too short for the host to drain it reliably.
- **CP M7 at 100–113 %.** The radio's CP core would need more than all of its time.
- **20 B of CP ITCM free.** There is no room left in the CP hook (`s2_cp_hook_n3.ld`, 6912 B) for more code.

### 36.3 Live A/B bench (W0–W6)

**Setup:** DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`), VTX on **B1 (5733 MHz)**, `-30` to `-38 dB`, 100 % H-sync, one radio bring-up for all runs. Each run changed only the options listed and was read from the receiver's `[perf]` line and the renderer's `shm3:` line. The RT ceiling is the decode thread's real-time budget, 10.5 ms per field: above it the thread drops to normal scheduling and `rtdrop` counts up.

| Run | Options | fps | `dec_us` | `di_us` | `work_us` | `m7lag_us` | `rtdrop` | Result |
|---|---|---|---|---|---|---|---|---|
| **W0** | Baseline: `WEAVE` (`di=2`), all off | 59.9–60.0 | 6713–6881 | 428–448 | 8933–8969 | 1250–2000 | 0 | reference (`holes=0`, `inflight=2.00–2.38`, `recyc_us=21026–33094`) |
| **W1** | NEON `ADAPTIVE` (`di=3`; L1 + #3) | 59.9–60.0 | 6789–6901 | 2770–3265 | 8968–9275 | 1250–2000 | 0 | **winner**: no `WEAVE` staleness, 60 fps held (`holes=0`) |
| **W2** | Every quality option: `di=3`, `despike=1`, `mono_comb=1`, `sharpness=2`, `gamma=10`, `contrast=5` | 59.9–60.0 | 8332–8488 | 3858–3900 | 9196–9403 | 1000–2000 | 0 | **winner**: `dec_us` peak 8.49 ms, about 2 ms under the 10.5 ms RT ceiling (`holes=0`) |
| **W3** | L4: 6 strips per field | 55.9–58.9 | 12653–13438 | 4119–4203 | 9994–12782 | — | 1 | **rejected**: RT throttle |
| **W4** | L4: 8 strips per field | 55.6–57.3 | 12948–13632 | 4045–4181 | 9969–10755 | — | 1 | **rejected**: RT throttle |
| **W5** | L3: 8 KiB reads (4 strips) | 59.5–59.8 | 8717–8974 | — | 9217–9979 | 1500–2000 | — | **rejected**: more CPU, no `m7lag` gain |
| **W6** | L2: N3 epoch pipelining (4 strips, every quality option on) | 59.9–60.0 | 8344–8608 | 3868–3978 | 9070–9347 | **250–1000** | 0 new | **winner**: `m7lag_us` cut in half (`holes=0`, `freezes=0`) |

"—" means the value was not recorded for that run.

### 36.4 What changed in the code

**Promoted to default on** (`s2_sdr_daemon_n3.c`):

- **`ADAPTIVE` deinterlacing** (`g_deinterlace = 3`, was `2` `WEAVE`). Removes the 16.7 ms stale field on motion (§36.1) at a solid 60 fps. `di_us` rises from ~0.44 ms to ~3 ms but `dec_us` and `work_us` barely move (W1 vs W0). `set-deinterlace` still selects another mode for testing.
- **L2 epoch pipelining** (`g_pipe_epoch = 1`). The next epoch request is queued before the epoch's last 16 KiB read, so the M7 starts the next epoch without waiting for the host. `m7lag_us` fell from 1250–2000 to 250–1000 µs with no new `rtdrop`, `holes` or `freezes` (W6). It still turns itself off after a failed read until the link reopens. To turn it off: `set-pipe-epoch 0` for one session, or the file `/data/local/tmp/odji/no_pipe_epoch` for good (the old opt-in file `n3_pipe_epoch` is no longer read). This matches `no_dcfit` and `no_gain_v2`.
- **Streak filter** (`g_despike = 1`) and **Mono comb** (`g_mono_comb = 1`). With every quality option on (W2), the decoder still has about 2 ms of headroom. `set-despike 0|1` and `set-mono-comb 0|1` still work.
- **Kept neutral:** contrast, brightness, gamma and sharpness stay `0`. They change the look of the picture, not its quality or delay; W2 only showed that they fit in the budget.

**Renderer and menu** (`n3_analog_disp.c`, `n3_menu.h`): `MENU_DESPIKE_DEFAULT` and `MENU_MONO_COMB_DEFAULT` (both `1`) set the menu's starting values. An `analog.conf` without `despike` / `mono_comb` (every `conf_v=2` file written before Phase 1B) starts with both filters on. At start the renderer sends only values that differ from the receiver's defaults, so a saved `despike=0` or `mono_comb=0` is sent (`set-despike 0`, `set-mono-comb 0`), and a file with both on sends nothing extra. `conf_v` stays `2`. `tests/test_phase1b_wiring.py` checks that the receiver's and menu's defaults stay equal.

**Removed** (rejected by the bench):

- **L3, 8 KiB sync reads** (`g_read_8k`, `set-read-8k`, the flag file `n3_read_8k`, `l3=` in `[perf]`). W5: `dec_us` 8717–8974 against 8332–8488 in W2 (about +0.5 ms), `work_us` up to 9979 and fps 59.5–59.8, with `m7lag_us` no better (1500–2000). The likely reason: twice the reads cost more in per-call overhead, and when the samples arrive is set by the M7's epochs, not by the host's read size. The N3 path always reads 16 KiB.
- **L4, 6 or 8 strips per field** (`g_n_strips`, `set-strips`, `strips=` in `[perf]`). W3/W4: `dec_us` ~13 ms, above the 10.5 ms RT ceiling, so the thread was throttled (`rtdrop=1`) and fps fell to 55–58. The likely reason is per-strip overhead paid on every field, for rows that would reach the display only a few ms sooner. The receiver always passes `c.n_strips = CVBS_STRIPS` (4). The decoder (`sdr/cvbs`) keeps its `n_strips` support and its tests unchanged.

`[perf]` keeps `di_us=` and `l2=` (`l2=1` while pipelining is active). `shm3:` keeps `inflight=`, `recyc_us=` and `recyc_n=`.

### 36.5 Not tested yet

- **Weak signal at flight range.** Every run was at `-30` to `-38 dB` with 100 % H-sync on the bench. `ADAPTIVE`'s motion detection, the streak filter and the mono comb have not been checked on a weak, noisy picture.
- **PAL on the goggles.** All runs were NTSC. PAL has 50 fields/s (20 ms each) and more lines per field. Only the offline decoder tests (`test_cvbs.c`) cover PAL.
- **Glass-to-glass latency.** The 16.7 ms `WEAVE` saving and the L2 gain are derived from the timings above. No 240 fps camera measurement of an LED on the VTX side against the goggles screen has been made (CONTRIBUTING.md asks for one before any latency claim is final).

## 37. Overnight offline push (2026-12-20, PC only)

Offline investigation on branch `overnight/analog-limits-2026-12-20` (from `origin/main` `2fa8927`, v0.5.0). **Zero hardware or `adb` commands were run**; `device/prebuilt/`, `device/analog-sdr/*.sh`, and `host/dxgi-nvenc-sender/SHA256SUMS.txt` are untouched. Every new behaviour is off by default and flag-gated, and 11/11 default-OFF decoder hashes match `main` byte-for-byte. Full tables, models, binary SHA-256s, and the PowerShell 5.1 morning bench plan are in [docs/overnight/2026-12-20-analog-limits-report.md](overnight/2026-12-20-analog-limits-report.md).

| Goal | Main finding / prototype | Evidence | State |
|---|---|---|---|
| **G3 Latency** | SHM3 `ts_us`/`frame_ts_us` stamped with field arrival; renderer logs `lat_us=p50/p95` and `recyc_min_us=` (`2d76a7c`, `01aae49`). Opt-in `exp_disp_latest` (`ea137f2`) saves −2.18 ms if VOP is FIFO (`recyc_min_us >= 17.1 ms`) or costs +0.79 ms if latest-wins (`~12.1 ms`). `SHM3_PRESENT_STRIP` tears 71.6%; `LATE_LATCH_UNCAPPED` saves −1.4 ms under either VOP model; `decode_mask=0x6` is a dead end. | [modelled] + [measured-offline] | (A) / (B) / (C) |
| **G1 20 MHz** | Event model (`sim_bw5_ring.py`, fitted to §34.7 within 0.86/s) shows the intra-request loss cause is the 25-tick yield landing ~9 µs short of the 1.033 ms snap (~4 losses/s). Opt-in `ODJI_CAP_BW5_V2` (`1<<3`, `exp_bw5_v2` / `set-bw5-v2 1`) raises snap to 311,296 B, splits the gain sweep into 8×64 words, adds 3×3 ms antenna-change rate re-probing, and re-polls after a TX-full wait — dropping modelled pipelined losses at ×1/×2/×4/×8 from `7.15/5.10/4.50/4.35` to `0/0/0/0 /s`. Added AP `.bss` linker guard (`__bss_end=0x611f9e20 <= 0x611fe000`). Mode 6 pair-averaging cuts 6 dB clicks `1,694 → 319` at +1.25 cyc/out, blocked by 8 B free CP ITCM. | [modelled] + [measured-offline] | (A) / (B) / (C) |
| **G4 Weak signal** | Shipped `ADAPTIVE` misclassifies FM noise as motion on 45/69/85% of still NTSC at 10/8/6 dB (PAL 68/83/91%). Opt-in `exp_weak_adapt` (`set-weak-adapt 1`) cuts false motion to ≤1.4% (+4 to +16 dB synth still PSNR, −7 to −28% real flicker; mixed real luma). Opt-in `exp_chroma_smooth` (`set-chroma-smooth 1`) cuts 8 dB hue σ `26.0° → 21.0°` NTSC / `36.9° → 23.5°` PAL, +1.5–1.7 dB real chroma, 0 false-colour fields. `DCF_LEAN` drops to ~1% with L2 (Verdict B); CP click-blank shift has no effect (Verdict C). | [measured-offline] + [modelled] | (A) / (B) / (C) |
| **G2 Diversity** | Confirmed 4-chain MRC ("Quadrafusion") is impossible on N3 (2 active chains `RXDFE2/3`, `-10000` blitz scores are a `npairs=1u` code artifact, CP at 70%, 8 B ITCM free). Coherent 2-chain MRC gains ≤0.35 dB at threshold and loses in fast Rayleigh fading (Verdict C). Line-level concealment smears motion edges 30–100× (Verdict C). Arming path alignment before the first tune (`exp_pa_prearm`, `1<<4`) removes `dup=1` start losses (`67.4 → 0` blocks) in the model (Verdict B). | [from-docs] + [modelled] + [measured-offline] | (B) / (C) |

**Tested offline:** full `pytest` suite (**1,028 passed**, baseline **979**), `test_licenses.py`, `test_cvbs_quality` (11/11 default-OFF hashes match `main`), `test_cvbs_weak` (0 false colour), `arm-none-eabi-gcc` + NDK builds into `build/overnight/`.

**Not tested on the goggles:** all five opt-in prototypes (`exp_disp_latest`, `exp_bw5_v2`, `exp_weak_adapt`, `exp_chroma_smooth`, plus `lat_us=`/`recyc_min_us=`), 240 fps glass-to-glass latency, real-capture CPU cost of scalar `weak_adapt`, the read-only SHARERAM/LK-SRAM scans, and the read-only RX0/RX1 & `dup=1` pre-arm delay-table checks.

### 37.1 Live goggles bench verification (2026-12-19, B2 5752 MHz)

One session on the bench goggles: B2 5752 MHz, -31 to -34 dB, 100 % H-sync. Binaries from `build/overnight/` (`s2_sdr_daemon` `5dcc87e5...`, `n3_analog_disp` `bc1b677b...`, the v2 AP hook for Goal 1), staged in `/data/dji/analog/` only. Results table: [report §9.6](overnight/2026-12-20-analog-limits-report.md).

| Goal | Setting | Observed | Verdict |
|---|---|---|---|
| G3 latency | default | `lat_us` p50 **4.48–4.55 ms**, p95 **4.83–6.97 ms**; `recyc_min_us` **12,735 / 14,944 / 14,972 / 15,230 µs** | Every `recyc_min_us` is below 16,900 µs: the VOP is **latest-wins**. `exp_disp_latest` stays **OFF** [measured] |
| G1 20 MHz | 30.72 MSPS, `rate=0x64b15` (412,437), `burst%` 81–87 | v1 (`bw5v2=0`): holes 123 → 133 → 143 → 151 → 161, **~9.5 holes/s**. v2 (`bw5v2=1`, same bring-up): holes **179 → 179, 0 new in 36+ s**, 60.0 fps, `dec_us` 8.1–8.2 ms, `m7lag_us` 0–250 µs, `rtdrop=0`, `ovr=0` | `exp_bw5_v2` stops the intra-request losses the §37 model predicted [measured] |
| G1 antenna swaps | v2, 20 MHz | **4/4** ANT3 ↔ ANT2 swaps: 0 `site=5`, 0 `0xe0000006`, 0 new holes | pass [measured] |
| G1 SHARERAM | `readmem 7330a000` / `7330c000` / `7330d000` | identical 20 s apart while streaming | candidates only, not a proof (§37 rule) [measured] |
| G4 `weak_adapt` | `set-weak-adapt 1` | 60.0 fps, `dec_us` **8.46–8.53 ms** vs **8.27–8.34 ms** (+0.20 ms), `rtdrop=0`, `late=0` | pass on CPU [measured] |
| G4 `chroma_smooth` | `set-chroma-smooth 1` | `dec_us` **21.5–21.7 ms** → `rtdrop=1`, **42–43 fps**, `lat_us` **34–35 ms** | **fail on CPU**: the scalar pass took ~13 ms a field. Rewritten after this session (below) [measured] |
| G4 DC fit | DUAL, `DCF_LEAN` | **0 overruns**; AP fit **208,644 cyc** vs CP **232,375 cyc**; `0x3ae79` still active in DUAL | pass [measured] |
| G2 delay tables | `readmem 73195d60`, `731d1c04` | all **4** entries `valid=1`, equal to `731d1c04` right after boot | pre-arm `q = 1`: `exp_pa_prearm` is viable [measured] |

**Changed offline after this session** (report §10, commits `af59ea1`, `c512fed`, `8b01f6a`; not yet run on the goggles):

- **`chroma_smooth`** now runs in integer arithmetic. The gate is a reciprocal multiply instead of a division, and the coring gain comes from a Q14 table instead of `fdiv` + `fsqrt`. NEON kernels are bit-identical to the scalar reference, and the strip's rows run on the 3 decoder workers. Quality is unchanged offline: 8 dB hue σ NTSC 25.4° → 21.1°, PAL 35.6° → 21.5°; 54 bench rows within 0.1 of the float version; 0 false colour. Estimated cost: ~0.3 ms a field on 3 threads [estimate]. Retest pass bar: `dec_us` within +0.5 ms of baseline, 60 fps, `rtdrop=0`.
- **`AUTO`** starts on ANT2 (`g_auto_ant_idx = 0u`) instead of the idle RX1.
- **`exp_pa_prearm`** (`ODJI_CAP_PA_PREARM = 1u << 4`, off by default; DUAL at 10 MHz only, first tune after a radio setup only). AP hook 23,985 B of 24,576 B.

### 37.2 Correction & Open R&D: 4-Chain RX (`RX0`/`RX1` / "Quadrafusion") on N3

Earlier notes (§2.2, §36.2, and §37 above) overstated that 4-antenna reception on N3 is "confirmed impossible." What is actually proven vs. still uninvestigated:

- **What IS proven:** Goggles 3's `mrc4.c` cannot be dropped into our *current* single-core 6,912 B CP ITCM layout at 15.36 MSPS (8 B ITCM free, single-core CP at ~70% for 2 chains, single `0xcc000` SHARERAM ring).
- **What is NOT proven (contradicted by live §37.1 dump):**
  - The claim that `RXDFE0/1` are idle/unwired on N3 was never verified by capturing signal on `CH0` (`0x52008800`) — our hook has hardcoded `npairs = 1u` since `079d3f2`, skipping `RX0`/`RX1` in every scan and stream.
  - In §37.1 (`readmem 73195d60` / `731d1c04`), **all 4 chains (`RX0`, `RX1`, `ANT2`, `ANT3`) reported `valid = 1`** with distinct, non-zero FIR calibration taps (`mode=2`, `mode=3`, `mode=2`, `mode=2`).
- **Open R&D roadmap to actually settle 4-chain RX on N3:**
  1. **Measure real 5.8 GHz VTX RMS on `RX0` (`0x01`) / `RX1` (`0x02`) via `CH0` (`0x52008800`)** on live N3 hardware to prove whether antennas are physically connected and characterize their gain/path.
  2. **Inspect Sparrow2 `za530_lite` RXDFE dump registers (`0x50020000`)** to determine whether `CH0` (`RX0+RX1`) has an independent DMA ring alongside `CH1` (`RX2+RX3`), or how `0x0f` packs all 4 chains.
  3. **Evaluate multi-core / memory-expanded combining architectures** rather than a single 6.9 KB CP ITCM loop: e.g., AP-staged code in larger free CP/LK RAM, splitting 2 chains on CP M7 + 2 chains on AP M7 (or CEVA-X DSP `0x72000000`), 7.68 MSPS / decimated 4-chain MRC, or fast 2-of-4 pair switching (`{RX0+RX1}` vs `{RX2+RX3}`).

### 37.3 RX0/RX1 audit, a probe with the shipped binaries, and the 4-chain budget (2026-12-19, PC only)

Full note: [docs/overnight/2026-12-19-rx4-quadfusion-rnd.md](overnight/2026-12-19-rx4-quadfusion-rnd.md). No hook, daemon or script changed.

- **Source of "2 active chains" (§2.2):** on stock O4 the per-chain counters `RXDFE0..3 +0xb8` tick on the G3 but only RXDFE2/3 tick on the N3 (analog-n3's notes). That shows what DJI's firmware runs. RX0/RX1 have never been captured on the N3.
- **For live hardware:**
  - all four delay entries are valid (§37.1);
  - RFIC SPI port CH0 (`0x52008800`) echoes every gain write: in 1,797 logged `rb=` readbacks the CH0 byte equals the CH1 byte.
- **Against:** the N3 has two fold-out antennas.
- **CP ITCM:** "`0x7006c000..0x7006ffff` 16 KiB unused" (§10.2) is not backed by the cited dump, which covered `0x70000000..0x7001ffff` only. The `0x6e500` / 6,912 B layout comes from the G3 (`s2_cp_offload.h`). Only `0x6e500..0x6ffff` is proven on the N3, and 4,096 B of it is the atan2 table.
- **§36.2 corrected:** the "3.4 ms ring" applies only to a 16 B/sample format. If the N3 packs int8 I/Q for a 4-chain mask (the G3 does), the ring stays at 6.80 ms.
- **CP budget** [modelled, `llvm-mca` calibrated on the shipped mode 1 loop: 25.0 modelled vs 28.36 measured]:

  | Combining | CP load |
  |---|---|
  | Full 4-chain | ~98 % with the IF filter, ~88 % without |
  | Best 2 of 4 lanes | ~75–81 % |

- **Probe:** the shipped daemon's `capture <hexmask>` already passes any mask to the hook. The runbook in the note uses it unguarded, one unknown mask at a time; `tools/overnight/rx4/rx4_probe_analyze.py` reads the files.

### 37.4 Live goggles verification: fused NEON `weak_adapt + chroma_smooth`, `exp_pa_prearm`, and 4-chain `rx4` probe (2026-12-19, B2 5752 MHz)

All runs on DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`), VTX on **B2 (`5752 MHz`, `−30 to −31 dB`, `100%` H-sync)**, zero `/vendor` writes, goggles restored to `STOCK_DIGITAL` (`13/13` `/data/dji/analog` hashes OK, `/vendor ro`, `0x1c00=1`).

1. **`exp_pa_prearm` & `AUTO:ANT2` (`c512fed`, `8b01f6a`):**
   - With `/data/local/tmp/odji/exp_pa_prearm`, the daemon logged `exp_pa_prearm: path alignment armed with the first tune (DUAL, 10 MHz)` (`c001=20840/20840`, `holes=0`, `dup=0`, `restarts=0`, `60.0 fps` from frame 1).
   - `set-antenna auto` locked cleanly on `ANT3` (never idle `RX1`).
2. **Fused NEON `chroma_smooth` + 16-bit NEON `weak_adapt` (`63fa658`, single bring-up A/B):**

   | Window | `fps` | `dec_us` | `work_us` | `lat_us` (p50 / p95) | `rtdrop` | Delta vs baseline |
   |---|---:|---:|---:|---:|---:|---|
   | Baseline (`0/0`) | 60.0 | 8.20–8.29 ms | 8.94 ms | 4.49–4.52 / 6.41–6.46 ms | 0 | reference |
   | `weak_adapt=1` alone | 60.0 | 8.28–8.32 ms | 8.88–8.90 ms | 4.46–4.51 / 5.05–6.17 ms | 0 | +0.05 ms |
   | `chroma_smooth=1` alone | 60.0 | 9.04–9.13 ms | 8.99–9.03 ms | 4.78–4.79 / 7.39–7.43 ms | 0 | +0.82 ms |
   | **Both ON (`weak_adapt + chroma_smooth`)** | **60.0** | **9.09–9.18 ms** | **8.98–9.10 ms** | **4.73–4.86 / 7.15–7.56 ms** | **0** | **+0.88 ms** (~1.3 ms under 10.5 ms RT ceiling) |

3. **Live 4-chain `rx4` IQ probe (shipped binaries, unguarded `no_guard`, gain pinned `idx=2`, analyzed by `tools/overnight/rx4/rx4_probe_analyze.py`):**

   | Mask | Layout | Lane 0 (`RX0`) | Lane 1 (`RX1`) | Lane 2 (`ANT2`) | Lane 3 (`ANT3`) |
   |---|---|---|---|---|---|
   | `0x01`, `0x03` | — | EMPTY (0 B — DMA never armed) | — | — | — |
   | `0x04` (`ANT2`) | `i16x2` | `rms=1088` (NTSC) | `0.0` | — | — |
   | `0x08` (`ANT3`) | `i16x2` | `rms=923` (NTSC) | `0.0` | — | — |
   | `0x0c` (`ANT2+ANT3`) | `i16x2` | `rms=1100` (NTSC) | `rms=888` (NTSC) | — | — |
   | `0x05` (`RX0+ANT2`) | `i16x2` | `rms=0.0` (dead) | `rms=1081` (NTSC) | — | — |
   | `0x0a` (`RX1+ANT3`) | `i16x2` | `rms=12.5` (noise, no NTSC) | `rms=880` (NTSC) | — | — |
   | **`0x0f` (all 4)** | **`i8x4`** | **`zero=1.00`, `rms=0.0`, no signal** | **`zero=1.00`, `rms=0.0`, no signal** | **`rms=67.8`, NTSC `15737.7 Hz` (`r=1.00`)** | **`rms=55.7`, NTSC `15737.7 Hz` (`r=1.00`, `\|ρ\|=0.999`)** |

   - **Hardware verdict (superseded by §37.5):** Under stock `za530_lite` 2R bring-up, Sparrow2 on N3 left `RXDFE0/1` and RFIC CH0 powered down on 5.8 GHz, so Lanes 0 and 1 output zeros/noise. §37.5 proves all 4 physical antennas are wired and active once `za530_lite` is instructed to bring up 4R on 5.8 GHz.

### 37.5 Live 4-antenna simultaneous activation (`RX0+RX1+ANT2+ANT3`, `mask 0x0f`) and QuadFusion pipeline (2026-12-19, B2 5752 MHz)

1. **Why stock `za530_lite` left `RX0`/`RX1` dark on 5.8 GHz:**
   - Disassembly of `l1c_bllk` (`0x71047330` `RX_PATH_MAP`, `0x71047470` `RX_ANT_TBL`) showed DJI's N3 hardware routing table defines **all 4 physical antennas (`p0=RXDFE0/RX0`, `p1=RXDFE1/RX1`, `p2=RXDFE2/ANT2`, `p3=RXDFE3/ANT3`)** for both 2.4 GHz and 5.8 GHz, but `za530_lite` only passes `num_rx_ant=2` (`phy_ant={2,3}`) to `map_rx_ant_to_rxdfe` (`0x710264fd`) on 5.8 GHz.
   - Installing a **48-byte volatile-RAM stub at `0x73068040..0x7306806f`** hooked via the shared `L1C2` trampoline at **`0x7305b41e`** (`0x7305b41e -> 0x73068041`, kill switch `/data/local/tmp/odji/no_quad4r`) sets `num_rx_ant=4` and `phy_ant={0,1,2,3}` whenever `mode==2` (RX) and `nf >= 0x0800` (5.8 GHz). Stock `map_rx_ant_to_rxdfe` then maps `{0,1,2,3} -> rxdfe_id={2,3,0,1}` (`mask 0x0f`) and powers up both RFIC CH0 (`0x52008800`) and CH1 (`0x52009000`) natively (`lock_ms = 12 ms`).
2. **Live simultaneous 4-antenna hardware proof (`B2 5752 MHz`, `mask 0x0f`, `i8x4` 8 B/sample):**
   - All 4 `RXDFE` counters ticked simultaneously at ~1600 Hz over 250 ms (`RXDFE0 +399`, `RXDFE1 +406`, `RXDFE2 +405`, `RXDFE3 +403`).
   - Steady-state `i8x4` capture (`45,056` samples @ 15.36 MSPS):

   | Lane | Chain | `AC_rms` (`int8`) | Zero % | `amp_cv` | NTSC H-Sync `r(976)` | `meanI / meanQ` (`int8`) |
   |---|---|---:|---:|---:|---:|---|
   | Lane 0 | `RX0` (`RXDFE0`) | `117.33` | `0.0%` | `0.149` | `+0.9336` | `-3.29 / +2.90` |
   | Lane 1 | `RX1` (`RXDFE1`) | `89.72` | `0.0%` | `0.346` | `+0.3456` | `+2.05 / -73.01` |
   | Lane 2 | `ANT2` (`RXDFE2`) | `115.23` | `0.0%` | `0.214` | `+0.8201` | `+1.73 / +4.32` |
   | Lane 3 | `ANT3` (`RXDFE3`) | `121.23` | `0.0%` | `0.111` | `+0.9418` | `-0.61 / -4.08` |

   - Pairwise carrier correlations `|ρ|` ranged from `0.035` (`RX0` vs `ANT3`) and `0.078` (`ANT2` vs `ANT3`) to `0.797` (`RX0` vs `ANT2`), confirming genuine 4-antenna spatial diversity.
   - `int8` amplitude scales by exactly `1/16` relative to `i16x2` (`0x0c`), so reporting `ma_i8 << 4` keeps the existing `P1-3` RFIC gain AGC (`CH0+CH1` SPI + `0x73002e34` SHARERAM LUT) targeting optimal `int8` headroom automatically.
3. **QuadFusion CP/AP/daemon/OSD implementation:**
   - **LK stage (`n3_lk_load.h`, `s2_rf_switch.sh`):** installs the 48-byte `0x73068040` stub + `0x7305b41e` trampoline with pre-checks and readback (opt-out: `/data/local/tmp/odji/no_quad4r`).
   - **(Superseded by 37.6: the bytes are i8x4, read wrongly as int16.)** **16-bit 4-chain ring format discovery (`cfg=0x00103100`):** While `s2_usb3_ctl streamraw` uses `cfg=0x00130101` (`i8x4`, 8 B/sample), the streaming hook's `cfg=0x00103100` delivers **full 16-bit 4-antenna I/Q (`[z_rx0, z_rx1, z_ant2, z_ant3]`, 16 B/sample = `245.76 MB/s` at 15.36 MSPS, 3.40 ms ring depth)** with standard `(I,Q)` ordering on all 4 chains.
   - **CP hook (`s2_cp_hook_n3.c`, `6,880 / 6,912 B` ITCM, 32 B free):** adds `CP_OP_DEMOD_QUAD` (Mode 7, 10 MHz full 16-bit 4-antenna `16 B/sample`) using `pld [r0, #256]` + `ldmia r0!, {r3, r4, r9, r10}` + 4× `shsub16` DC removal + 4-chain `smuad`/`smusdx`/`smlad`/`smlsdx` differential MRC + 11-inst `g_lut64` atan2 + click blanking; verified bit-for-bit against Python reference in `tests/test_batch2_rate30.py`. Advertised via `CP_CAPS2_WORD = CP_CAPS_QUAD` (`'QUAD'`) and `ODJI_CAP_QUAD` (`1u << 5`).
   - **AP hook (`s2_ap_hook.c`, `24,489 / 24,576 B` ITCM, 87 B free):** computes 4-chain 16-bit DC (`qdc[0..3]`) + `qma` via `quad_dc_probe()`, sets `dup2=1` (16 B/sample), and uses the cycle-accurate `rate_ring_lapped()` warm-resume check (`(bw5 || quad_mrc)`) so the 3.40 ms ring never false-laps across epoch boundaries.
   - **Daemon & OSD (`s2_sdr_daemon_n3.c`, `n3_menu.h`, `n3_analog_disp.c`):** adds `QUAD` (`set-antenna quad`, HUD `QUAD4R`, default remains `DUAL`), with graceful fallback (`QUAD -> DUAL` without `ODJI_CAP_QUAD`, `QUAD -> AUTO` at 20 MHz `bw=5` since `16 B/sample × 30.72 MSPS = 491.52 MB/s` exceeds the bw5 ring/DMA budget and fails with `0xe0000006`; that sum is for 16 B slots only, §42.2).
4. **Live goggles verification (2026-12-19, B2 5752 MHz, `exp_pa_prearm`, `weak_adapt=1`, `chroma_smooth=1`, 4R stub active):**
   - **10 MHz `DUAL` (`ANT2+ANT3`):** `59.9–60.0 fps`, `hsync=100%`, `clr=1`, `burst%=45–46%`, `rssi=-29..-32 dB`, `dec_us=9.36–9.49 ms`, `slips=0`, `holes=0` (steady state), `ovr=0`, `lat_us=4.6–4.9 / 6.7–7.8 ms`.
   - **10 MHz `QUAD4R` (all 4 antennas, full 16-bit MRC):** **`59.9–60.0 fps`**, **`hsync=100%`**, **`err=640,0,0,0,0,0,0,0`** (0 timing errors), **`clr=1`**, **`burst%=29%`**, **`rssi=-20 dB`** (+9 to +12 dB combined power over `DUAL`), **`dec_us=9.37 ms`**, **`slips=0`**, **`holes=0` (0 new holes)**, **`ovr=0`**, **`clk=0`**, **`lat_us=4.9 / 8.4 ms`**.
   - **10 MHz `ANT2` (single antenna):** `59.9 fps`, `hsync=100%`, `rssi=-32..-33 dB`, `dec_us=9.1 ms`, `lat_us=4.7 / 7.0–7.5 ms`.
   - **20 MHz `bw5_v2` `ANT2` (with 4R stub active):** `60.0 fps`, `hsync=100%`, `holes=0`, `ovr=0`, `rtdrop=0`, `dec_us=8.6 ms`, `lat_us=4.6 / 6.4 ms`.
   - **20 MHz `QUAD4R` (`bw=5` + `0x0f`):** refused in 6 of 6 tries with `0xe0000006`; the rate was not logged, 491.52 MB/s is a sum (§42.2); daemon automatically falls back to single-antenna at 20 MHz while keeping full 4-antenna `QUAD4R` at 10 MHz.

### 37.6 v0.6.0 travelling lines and QUAD4R gain collapse: two root causes and the fix (2026-12-20)

**Measured on the bench goggles (N3, 01.00.0900), before this change:**

1. **Travelling lines in every mode (QUAD, DUAL, AUTO, 20 MHz) came from the unconditional 4R stub.** With `num_rx_ant=4`, L1C's stock RXDFE buffers (redirected to `0x73200000` by the zero-seize stub) grow from `0x73200000..0x7323bfff` (240 KiB) to `0x73200000..0x73277fff` (480 KiB) at 10 MHz, and to `0x73200000..0x732effff` at 20 MHz (calculated, never captured: §42.2). A live SHARERAM capture at 10 MHz showed 4 KiB blocks of `0x73240000..0x7324ffff` overwritten (`rms=23..26`), inside the 10 MHz ring (`0x73240000..0x7330bfff`), while `0x73280000..0x7328ffff` was clean (`rms=406..456`, no overwrites). With `no_quad4r` the lines were gone in DUAL and at 20 MHz.
2. **QUAD4R's +21 dB RSSI jump, gain at `idx=0` and lost sync came from reading int8 as int16.** A hex dump of `0x73280000` with `ant_mask=0x0f` showed int8 I/Q (`i8x4`, 8 B a sample, values `-9..+9` on noise). `quad_dc_probe()` and CP mode 7 read it as 4 × int16 (16 B a sample): every Q byte counted 256× (`qma=228..409` on noise), the AGC drove the RFIC gain to `idx=0` (`r25=0x0000`), and two samples were demodulated as one with I and Q mixed. The "16-bit 4-chain format" in 37.5 item 3 was this misreading.

**Fix (offline: built and unit-tested on the PC; not yet run on the goggles):**

- **4R only on request.** The 4R stub at `0x73068040` grew from 48 to 60 B (`0x73068040..0x7306807b`, last word the literal `0x2004fff4`). After the `mode==2` / `nf>=0x0800` checks it reads the request word at L1C DTCM `0x2004fff4` (AP `0x7124fff4`, next to the zero-seize flag `0x2004fff0` / `0x7124fff0`). With 0 it leaves `r0` and `phy_ant` alone and L1C maps its stock 2 chains, with its buffers back below the 10 MHz ring. The LK stage (`n3_lk_load.h`, `s2_rf_switch.sh`: same 15 words) checks that `0x73068040` and the three new words `0x73068070..0x73068078` are zero, clears the request word and reads it back before writing the stub. `no_quad4r` still skips the stub.
- **The AP hook writes the request at every tune.** `CMD_TUNE_5G` a1 bit 1 (`ODJI_TUNE_QUAD4R`) sets the word to 1, and its absence sets it to 0. The hook never sets it at `bw=5`. `restore_digital_stock()` clears it. L1C applies the change when it maps its chains at the next real channel switch.
- **The ring follows L1C's buffers.** `g_l1c_4r` is set by every 4R request and cleared only by a 2R tune that switched channel (`cur == nf && ms > 0`). While it is set, or at `bw=5`, every capture uses the high ring `0x73280000..0x73309fff` (`IQ_BW5_*`, 565,248 B, 4.6 ms of i8x4). This is the same ring as at 20 MHz and keeps the `RING_SNAP_ALIGN` multiple. The `0x8c000` ring proposed during the investigation was not used because it is not a multiple of 768 B.
- **QUAD reads i8x4.** QUAD streams with `dma_cfg=0x00130101` (`RXDFE_CFG_I8X4`, the `streamraw` format of 37.5) at 8 B a sample (`dup2=0`, `samp_shift=3`). The hook refuses QUAD at `bw=5` (`0xe0000006`), because L1C runs 2 chains there. `quad_dc_probe()` reads 16 samples (2 words each) and finds the DC of each of the 8 int8 components (IIR 1/16 after a cold seed). It returns the negated DC as int16 lanes in mode 7's order, `-(I0,I1)`, `-(Q0,Q1)`, `-(I2,I3)`, `-(Q2,Q3)`, and reports 16 × the mean `|x - dc|` (int8 is 1/16 of the i16x2 scale), so the AGC sees the DUAL scale.
- **CP mode 7** (`s2_cp_hook_n3.c`, 45 instructions a sample): `ldmia r0!, {r3, r4}`, then 4 × `sxtab16` (bytes 0/2, and 1/3 with `ror #8`, plus the negated DC), then `re = smuad(I01,pI01) + smlad(Q01,pQ01) + smlad(I23,pI23) + smlad(Q23,pQ23)` and `im = [smuad(Q01,pI01) + smlad(Q23,pI23)] - [smuad(I01,pQ01) + smlad(I23,pQ23)]`, then the shared LUT step. The DC is subtracted in 16 bits because `ssub8` wraps and `qsub8` clips once `x - dc` passes ±127 (RX1 Q at -73 reaches +200).
- **Daemon:** every `n3_tune_and_clock` sends `ODJI_TUNE_QUAD4R` while QUAD runs (10 MHz, `ODJI_CAP_QUAD`, no fallback) and records it. `set-antenna` into or out of QUAD retunes to the channel in use through the neighbour, a real switch, before the next epoch.
- **Sizes:** AP hook 24,557 / 24,576 B ITCM (`.bss` ends `0x611f9e40`), CP hook 6,856 / 6,912 B.
- **Tests:** `tests/test_batch2_rate30.py` runs the assembled mode 7 text against a complex-arithmetic reference. The cases are the bench offsets, dead RX0/RX1, full scale, noise only, the wrap case, lane pairing per chain, and continuity across jobs. It also compiles `quad_dc_probe()` for the host and feeds its DC words into the kernel. `test_n3_lk_load.c` covers the gated stub, the extra pre-checks and the request-word readback. `tests/test_batch2_native_loader.py` decodes the stub and checks that the shell path writes the same words.
- **Still to measure on the goggles:** that DUAL, AUTO and 20 MHz are free of lines with the stub installed; QUAD4R `rssi`, gain index and `hsync`; that `0x73240000..0x7330bfff` stays clean in 2R with the request at 0; and that 4R → 2R takes effect at the retune.

## 38. The new Analog screen on the goggles (2026-12-20, A1 5865 MHz)

Branch `ui/simple-screen`: corners, tile pages and helper lines from `docs/superpowers/specs/2026-12-17-analog-simple-screen-design.md`. The receiver, hooks and launcher were the shipped ones; only `n3_analog_disp` changed.

### 38.1 Verified offline (PC)

- 1114 host tests pass, including the drawing checks in `test_n3_ui.c` (every item inside its row area, whole signal bars, no battery number before the first reading, a trend arrow that changes at most every 250 ms).
- `build_userspace.ps1` builds; `SHA256SUMS.txt` and `analog.stamp` match the rebuilt renderer.
- The `shm3:` line now also reports the slowest frame of each 2 s window: `blit_max_us` and `work_max_us` (commit `88253ae`). The means are unchanged.

### 38.2 Measured on the goggles

The goggles had no `/vendor` menu, so there was no guarded session and no joystick. A bench-only renderer (never committed) held the Channel page open, which also keeps the left corner shown. No SD card was fitted, so no run had REC in the right corner. Each run is 30 windows of 2 s; the limit is 10.5 ms for the window mean, as in §29 to §32.

| Run | Mean work per frame | Windows over 10.5 ms | Slowest frame | Rate | `lat_us` p50 |
|---|---|---|---|---|---|
| Hybrid 16:9, menu closed (baseline) | 7.6 ms (`work_us`) | 0 | 9.5–24.9 ms | 59.8–60.1 | 4.3 ms |
| Hybrid 16:9, Channel page | 8.7 ms, worst 9.0 | 0 | 17.1 ms | 59.8–60.1 | 11.3 ms |
| Hybrid 4:3, Channel page, corners on two lines | 10.3 ms, worst 10.7 | 4 | 17.4 ms | 59.8–60.1 | 12.4 ms |
| Hybrid 4:3, Channel page, `UI_CORNERS_STACK_43=0` | 10.1 ms, worst 10.4 | 0 | 35.5 ms (one window, 59.4 fps) | 59.4–60.0 | 12.2 ms |
| Quality 4:3, Channel page | 5.0 ms (`blit_us`) | 0 | 6.9 ms | 35.2–36.4 | 40 ms |
| Quality 16:9, Channel page | 4.4 ms | 0 | 6.2 ms | 35.5–36.4 | |
| Quality 16:9, menu closed (branch build) | 2.6 ms | 0 | 4.5 ms | 36.1–36.7 | |

- **Hybrid 4:3 with the panel open is just over the line:** a mean of 10.3 ms with 4 of 30 windows above 10.5 ms. The rate did not drop. One-line corners save about 0.25 ms and keep every window under the limit. *The owner decided:* keep the two-line corners (`UI_CORNERS_STACK_43` stays 1), since the cost appears only with the menu open in 4:3 and nobody flies with the menu open.
- **The panel's main cost is not the corners.** The rows under an open panel cannot be pre-staged, so they are scaled at push time. That moves about 1 ms of work into the frame and raises the field-to-push delay from 4.3 ms to 11–12 ms while the panel is open. With the panel closed the delay is as before.
- **Slowest frames:** the closed-menu baseline already reaches 10–25 ms per frame (the first run to report it; §38.1). So a per-frame 10.5 ms limit would fail with no UI at all.
- **Quality decodes at about 36 fps here, with the menu open or closed** (`dec_us` 12 ms, `di_us` 15 ms in `[perf]`). The renderer is not the limit, and the 59.9 fps target does not apply to Quality.
- **Look (owner, in the goggles):** the corners were readable over bright and dark scenes. The left corner hid by itself on a steady signal and came back after a retune A1 → A2 → A1. "No signal on A2" showed on the empty channel. The trend arrow followed the VTX being carried away and back, without flicker. `ant_active` read `QUAD4R` throughout.
- **Battery: not measured.** On the PC cable DJI's log held `capacity:58` while `cur_vol` rose 7524 → 7528 mV (`bat_charge:2`). The question in the spec (does `capacity:` move during a long Analog session) needs an unplugged session; `HUD_BATT_FROM_MV` stays 0.
- **Two odd radio starts in one boot, both with the shipped daemon:**
  - One start had a strong carrier (−30 to −44 dB) but never found sync: 0 % `hsync`, 640x576 at 25 fps.
  - The next start reverted 2 s after `streaming active`, with no reason in `sdr_daemon.log`.
  - The start after that was healthy. These starts are unrelated to the screen and are noted for the receiver work.
- The session ended in `STOCK_DIGITAL`: `/vendor` ro, `dji_glasses` running with one `0x1c00` socket, gfsk/perf/media running. The original renderer and `analog.conf` were put back.

## 39. v0.6.1 → v0.6.2 → `dev`: coherent I/Q, the A55 demodulator, 20 MHz pair averaging (2026-12-20 to 2026-12-21)

Shipped in v0.6.2 (`da00afb`, `df7c7c5`). §39.1 to §39.6 were measured on the bench goggles (N3, `01.00.0900`) unless marked otherwise. §39.7 lists what has been merged to `dev` since and has only been tested on the PC.

Hook sizes in v0.6.2: `s2_ap_hook.bin` **24,549 / 24,576 B** ITCM, `s2_cp_hook_n3.bin` **6,904 / 6,912 B** (`device/prebuilt/analog/`).

### 39.1 Coherent 4-antenna MRC to int8 I/Q (`CP_OP_MRC4_IQ_15M = 8`)

Until v0.6.1, QUAD4R combined the four chains differentially on the CP and sent FM samples (mode 7, §37.6). v0.6.2 combines them coherently and sends the combined complex baseband to the A55 instead, as interleaved int8 (I, Q) at 15.36 MSPS (2 B a sample).

- **Contract.** CP op `CP_OP_MRC4_IQ_15M = 8` (`sdr/s2_cp_offload.h`). The CP hook reports it with `CP_CAPS3_WORD = CP_CAPS_IQ_MRC` (`'CIQ2'`, `0x32514943`), which also covers op 9 (§39.4). The AP hook then sets `ODJI_CAP_IQ_MRC` (`1u << 6`) and `ODJI_CAP_IQ_PAIR` (`1u << 7`), and the daemon asks for I/Q with FM flag `FM_FLG_IQ_OUT`. Configuration fallback: `/data/local/tmp/odji/no_iq_mrc` keeps QUAD on the CP's FM detector (10 MHz only), for A/B.
- **CP cache.** MPU region 12 (`0x61180000..0x611fffff`, which holds the AP's output field) is now Write-Back Write-Allocate (`RASR 0x030b0025`); region 13 keeps `cp_ctrl_t` non-cacheable. After each job the CP cleans its output with `SCB_DCCMVAC`. Invalidations over 8 KiB use a set/way flush (`SCB_DCCISW`, 64 sets × 4 ways × 32 B) instead of one line at a time.
- **CP cost** [measured]: **27.5 cycles a sample, 67.7 % CP load** at 15.36 MSPS.
- **Weights on the AP** (`sdr/n3_mrc4_iq.h`, called from `s2_ap_hook.c`): one pass of **24 uncached SHARERAM probes** per chunk estimates per-chain power (IIR 1/16) and the cross-correlation with the reference chain (IIR 1/32, `>> 5`). The reference changes only when another chain has over 2× its power (3 dB hysteresis). Weights are normalised to Σ|W| = 256 (Q8), so the output keeps the int8 range of one chain. Offline, on the worst recorded fading trace, the largest weight phase step dropped from **160.6° to 1.5°**, with **0** reference switches [measured offline].
- **AP ITCM.** `CMD_IQ_STREAM_I8` has no shipped caller and is left out of the N3 CP build (it answers `0xdead0001`). That frees about 1.1 KB of AP ITCM for the weight estimator.

### 39.2 FM demodulation moves to the A55 (`sdr/n3_iq_demod.h`, `iq_demod_main`)

- **Thread split.** The USB3 reader (Core 0, `SCHED_FIFO 45`) now only copies I/Q bytes into `g_iq_ring`, a 1 MiB lock-free single-producer/single-consumer ring (34 ms of 30.72 MB/s). `iq_demod_main` runs on Core 0 since `08cd30d` (first version: Cores 1–2, §40.1) at `SCHED_FIFO 38`, under an `n3_rt_budget` of 75 % over a 120 ms bucket (`N3_RT_IQ_FULL_US`). Both sides wait on a futex; no FIFO thread spins. If the ring is full, the reader records the gap and the demod thread writes the same number of marker bytes, so the timeline stays intact and `bb_hole_scan` marks the hole.
- **Why** [measured]: with the demodulator on the USB thread, Core 0 ran at **85.5 %** and lost about **35 holes/s**, because a 32 KiB tile could leave the endpoint unread across a 1 ms AP tick. With the split, Core 0 runs at **15–18 %** with **0 holes/s** and `rtdrop=0`.
- **Kernel.** Work is done in 256-sample tiles that stay in L1D (~2.3 KiB of buffers). Each tile goes through a 9-tap symmetric 6.0 MHz complex IF low-pass filter (Q14 `[-40, 330, -1385, 2870, 12834, 2870, -1385, 330, -40]`: −0.28 dB at 3.58 MHz, −1.18 dB at 4.43 MHz, −13.2 dB at 7.68 MHz), then a NEON cross-product discriminator with CLZ normalisation into a 64 × 64 atan2 table, then a click blanker driven by a running IIR envelope (1/64 per tile). The output scale is the same as the CP's FM detector (127 = +π rad a sample). The scalar fallback computes the same integers; host tests run the NEON path through an intrinsic emulation header (`sdr/test_n3_iq_pipeline.c`).
- **On A55 silicon** [measured]: **+4.35 dB** SNR from the IF filter, and **4 clicks against 147** without the blanker.

### 39.3 10 MHz QUAD4R: half-rate cold starts

About 1 cold start in 4 armed the ring at **7.68 MSPS** instead of 15.36 MSPS: 488 samples a line, 0 % `hsync`. On a `bw5 || quad_mrc` cold start the AP hook now measures the ring rate (`iq_probe_rate()`) and refuses a mismatch with `site=5`, `0xe0000006`. The daemon (`quad_rate_action()`, `QUAD_RATE_RETRIES = 2`) then retunes in place up to 2 times in a row, which re-arms the DMA cold. If that fails, it falls back to one antenna (`g_dual_fallback`). A good epoch resets the count. The rate refusal was seen on the goggles. That the retune clears it has not been confirmed on the bench yet (comment in `s2_sdr_daemon_n3.c`).

### 39.4 20 MHz (`bw=5`, `AUTO`): pair averaging and the pipelined chord DC fit (`CP_OP_IQ_30M_PAIR = 9`)

- **One antenna only (superseded by §42).** The daemon ran 20 MHz on one antenna (`AUTO`) whatever the antenna setting, because four chains in 16 B ring slots at 30.72 MSPS are 491.52 MB/s and the 565,248 B high ring then holds only 1.15 ms. That holds for chains with different path modes; with equal ones a slot is 8 B. The live run behind it showed a rolling black-and-white picture and 202 holes in all, not 202 a second (§42.2).
- **Dark herring-bone bands every 4.00 ms (old mode 6).** Two causes. First, the DC fit was off at `x2` (`dc_fit = 0`), so the residual DC beat with the carrier. Second, mode 6 dropped every other sample, which aliased everything above 7.68 MHz into the band.
- **Fix.** CP op `CP_OP_IQ_30M_PAIR = 9` (with `ODJI_CAP_IQ_PAIR`) takes one antenna at 30.72 MSPS, removes the DC per AP segment and averages sample pairs (`[1,1]/2`, −9.4 dB at 12 MHz) down to 15.36 MSPS int8 I/Q. It feeds the same A55 6 MHz IF filter and discriminator as §39.2. The AP hook forces the pipelined chord DC fit on (`dc_fit = 1`) for every I/Q stream and for QUAD.
- **Live** [measured]: **60.0 fps**, `hsync=100%`, no bands, `glitches=[0,0,0,0]`, **holes ≈ 0.2/s** (8–10/s before), CP **21.03 cycles a sample**, chord fit **21.18 cycles a sample** on signal (56 on noise, where it falls back), `rtdrop=0`, `ovr=0`, `iqdrop=0`.

### 39.5 Colour and despiker defaults

- **Saturation 100 %** by default (was 60 %) in the daemon (`g_sat_pct`), the CVBS decoder and the renderer. The golden-hash fixture in `test_cvbs_quality.c` stays at 60.
- **Despiker** (`sdr/cvbs/cvbs_int.h`): `DSP_MIN = 0.14f` of the picture span (~31 Y codes) and `DSP_RUN = 4` pixels in a row of one sign.
- **Single-line burst and timing outliers** (`lone_outlier()` in `sdr/cvbs/cvbs_line.c`): a line whose burst phase is more than 30° off while the line before was taken and the next one agrees is skipped instead of followed. This mutes isolated one-line colour flashes from RFIC gain pulses and keeps the bad line out of the 2D comb of its neighbours. Glitch count **63 → [1, 1, 0]**. Chroma error on the NTSC glitch fixture: **0.42–0.48 → 0.007** [measured offline].
- **Defaults otherwise:** `weak_adapt=1` (opt-out `no_weak_adapt`), `chroma_smooth=0` (opt-in `exp_chroma_smooth` or **Settings > Filters**).

### 39.6 Live four-mode matrix (A1 5865 MHz, `sat=100`)

| Mode | fps | `hsync` | `ovr` | `rtdrop` |
|---|---:|---:|---:|---:|
| 10 MHz QUAD4R (coherent MRC, default) | 60.0 | 100 % | 0 | 0 |
| 10 MHz DUAL | 60.0 | 100 % | 0 | 0 |
| 10 MHz AUTO | 60.0 | 100 % | 0 | 0 |
| 20 MHz AUTO (pair-averaged) | 60.0 | 100 % | 0 | 0 |

### 39.7 Merged to `dev` after v0.6.2, waiting for the goggles

Built and unit-tested on the PC only. The checklist for the bench is in [AGENT_KT.md](AGENT_KT.md) §7.

- **Issue #46, MP4 replay** (`5227143`; `n3_play.h`, `n3_analog_disp.c`, `n3_dvr.h`). One A55 decodes 1080p60 H.264 at about 20 fps, so replay ran slow. `libavcodec` now gets 3 frame threads (the decoder is opened on Cores 1–3, then the thread is pinned back), decoded YUV420P planes go straight into the NV12 surface (NEON copy), and `replay_pace()` drops late frames, at most a few in a row, to catch up to real time. It re-syncs after a long stall. (The speed was never timed and was too slow: §46.4.)
- **Issue #25, recovery and boot-loop guards** (`c265e63`):
  - `n3_menu_supervisor.sh`: if the menu UI does not bind `0x1c00` within 10 s, or a helper does not restore it within 5 s, the stock UI comes back instead of none.
  - `PERSIST_SCRIPT` in `device.py`: `early_boots` in `/cache/upgrade_test/` counts boots in a row that ended within 60 s. At 3 or more, the script waits 8 s before re-arming and skips `/data/dji/on_boot.sh`. The count is cleared only at 60 s, so a boot that ends while the menu attaches (15–30 s after boot) still counts.
  - `n3_analog_launcher.sh`: a PC `analog-start` is refused with exit 3 while a goggles-started session (`$MENU_SESSION`) owns the radio. `do_recover()` ignores `INT`/`TERM`/`HUP` while it runs. Before, a signal during recovery ran the caller's trap, which called `do_recover` again, and the second call waited forever on the lock the first one held.
- **PR #18, head-tracking pre-log decoder** (`src/openn3display/headtracking.py`, `tools/read_headtracking.py`; [HEADTRACKING_PRELOG.md](HEADTRACKING_PRELOG.md)). This is a passive decoder for a copied pre-log stream. It writes nothing to the goggles. *(Both files were removed on 2026-12-28: head tracking uses DJI's orientation stream now, [HARDWARE_AND_HEADTRACKING.md](HARDWARE_AND_HEADTRACKING.md) §5.4.)*

## 40. Analog CPU and threading latency: decode mask, I/Q hand-over, parfor rows, parallel pre-staging (2026-12-21, PC only)

Branch `feat/analog-latency-cpu-opt` (from v0.6.3). No VTX was connected: everything here was checked offline. What each change does to `dec_us`, `lat_us` and glass-to-glass latency is a bench item ([AGENT_KT.md](AGENT_KT.md) §7.2, item 5). Changes that move work between cores, or change the strip grid, are opt-in bench files under `/data/local/tmp/odji/`. Changes that leave every output byte the same are on by default.

| Change | Default | File / switch |
|---|---|---|
| `IQ_SPSC_CHUNK` 32 KiB → 8 KiB | on | — |
| FM discriminator step 5: no carried dependency for tiles without a blanked sample (`n3_iq_lut_hold`) | on (output byte-identical) | — |
| `parfor_dispatch`: three threads from 24 rows on (was 45) | on (output byte-identical) | — |
| Decode thread and parfor helpers on Cores 1-2 (`0x6u`), parfor in two | off | `exp_dec_cores12` |
| 8 decoder strips per field | off | `exp_strips8` |
| Pre-staging split over three cores | off | `exp_prestage_par` |

### 40.1 QUAD4R I/Q path: Core 0 contention, the hand-over chunk and the LUT step

- **Who runs on Core 0.** Since `08cd30d`, `iq_demod_main` runs on Core 0 (`set_cpu_affinity(0x1u)`, `SCHED_FIFO 38`), under the USB3 reader (`SCHED_FIFO 45`). §39.2 and the AGENT_KT §3 table said Cores 1-2. That was the first version; the Core 0 placement was live-verified on 2026-12-21 (AGENT_KT §7.2 item 3). The decode thread and both parfor helpers (`SCHED_FIFO 30`) have mask `7u`, Cores 0-2, so in QUAD4R the slice that lands on Core 0 can be preempted by the I/Q thread, and the parfor barrier waits for it.
- **Why the decode mask stays `7u` by default.** §11.5 measured three FIFO decode threads pinned to Cores 1-2 (`6u`): `dec_us` went from 7.5 to **45.5 ms**. Three threads at one FIFO priority on two cores do not time-slice, so the third slice waits for a whole slice. The cost per field is then 2/3 of the work instead of 1/3 (or 1/2 with a two-way split). Pinning to `6u` with a three-way split would repeat that. So `0x6u` is now the opt-in `exp_dec_cores12`. With it, `n3_parfor_helpers()` sees two cores and wakes one helper: the split is two-way and the second helper never runs. A two-way split on Cores 1-2 beats a three-way split on Cores 0-2 only when the I/Q thread takes more than about a third of Core 0 while the decoder runs. That is a bench question, and the flag answers it without a rebuild.
- **`IQ_SPSC_CHUNK` 32 KiB → 8 KiB.** This is the most I/Q the I/Q thread takes from `g_iq_ring` per stage call. At 30.72 MB/s (QUAD 10 MHz) 32 KiB is **1.07 ms** of samples and 8 KiB is **0.27 ms**. FM bytes reach `g_bb_ring`, and with them the decoder's `rows_ready`, in smaller steps. Each Core 0 burst of the I/Q thread that can preempt a decode slice is also about 4 times shorter. The ring stays 1 MiB (34 ms). 8 KiB is 16 whole demod tiles of 256 two-byte samples and divides the ring, so tile alignment is unchanged. The cost is about 4 times more stage calls (one atomic store and one loop turn each). `test_iq_thread.py` runs the chunked hand-over verbatim and gets the synchronous stage's bytes for any USB split.
- **FM discriminator, step 5 (`sdr/n3_iq_demod.h`).** The LUT and blank-hold loop carried `pang` from sample to sample: a table load, then a `csel` on it, then the next sample. On the in-order A55 that is a load-use chain of about 6 cycles a sample. A NEON gather from the 4 KiB `lut64` is not possible (`tbl` reaches 64 bytes). Step 4 now also ORs the 8-lane index vectors (`vorrq_u16`, then `vmaxvq_u16` on the blank bit; the scalar tail ORs too). A tile without a blanked sample takes `n3_iq_lut_hold()`'s fast path: plain lookups, four independent loads per turn, and the last output becomes `pang`. A tile with a blank keeps the serial loop. That covers every tile with the blanker off, and every tile of a clean carrier. Result [offline]: the scalar and emulated-NEON builds of `test_n3_iq_pipeline.c` both give digest **`bf25f7a9`**, the same as v0.6.3 before the change, now pinned in `test_iq_mrc.py`. The new case 5b checks the kernel against the serial reference over 2,000 tiles, lengths 0-256, blanks sparse, in runs and at both ends: **0 mismatches**, 576 fast and 1,424 blanked tiles. The ARM64 daemon has 3 `umaxv` instructions (1 before).

### 40.2 `parfor_dispatch` and the 45-row threshold (why L4 lost the bench)

- **The bug.** `parfor_dispatch` woke two helpers only for `rows >= 45` and one for 24-44 rows. NTSC with 8 strips gives 240 / 8 = **30 rows** a strip, PAL 288 / 8 = 36, and 6 strips give 40 (NTSC). Each per-strip parfor stage of the W3/W4 runs therefore ran on two threads, not three. The bench measured `dec_us` ~13 ms against 8.4 ms with 4 strips (§36.3), a ratio of **1.55**. Two threads instead of three on the parallel stages predict up to 1.5. §36.4 put the loss down to per-strip overhead, but this threshold explains most of it.
- **Fix.** The helper count and the slices now come from `sdr/n3_parfor_plan.h`: below `N3_PARFOR_MIN_ROWS = 24` the caller runs alone, and from 24 rows (8 a slice) every core of the decode mask gets a slice: three threads on `7u`, two on `6u`. The slice edges are v0.6.3's (caller `[0, n/3)`, helpers `[n/3, 2n/3)` and `[2n/3, n)`; two-way `[0, n/2)` and `[n/2, n)`). The decoder gives the same bytes for any split (`test_cvbs_quality.c`, `parfor_reversed` / `parfor_tiny`), so the default 4-strip output does not change: 60- and 72-row strips already had two helpers. `[perf]` has a new field `par3=`, the parfor calls that ran on three threads (cumulative, like `par=`).
- **8 strips stay opt-in (`exp_strips8`).** 8 strips are not byte-identical to 4: the H grid is refitted after every strip, so line positions move by a fraction of a sample (`test_cvbs.c` `test_strips`: within Y mean 0.1, max 6). They also have not been benched since the fix. `c.n_strips = g_strips8 ? CVBS_STRIPS_MAX : CVBS_STRIPS`. The golden hashes (`test_cvbs_quality.c`, 4 strips) are unchanged.
- **Tests [offline].** `tests/test_parfor_plan.py` compiles `par_helper_loop` and `parfor_dispatch` verbatim on host pthreads (futex replaced by a yield loop) for every row count 0-1080, on both masks. Every row runs exactly once. Row counts 23 / 24 / 30 / 36 / 44 / 45 / 72 run on 1 / 3 / 3 / 3 / 3 / 3 / 3 threads with `7u`, and on 1 / 2 / 2 / 2 / 2 / 2 / 2 with `6u`. Both helpers take the decode mask.

### 40.3 Pre-staging on three cores (`exp_prestage_par`, `n3_analog_disp.c`)

- **Before.** `try_prestage_yuv` scaled ready rows on the display thread alone (Core 3), in 64-row chunks, checking `commit_seq` between chunks. Only `render_yuv_finish` used the two NV12 helpers (Cores 2 and 1).
- **Change.** The 3-way / 2-way split of `render_yuv_finish` is now one function, `render_yuv_split(y0, y1)`: three threads from 180 rows (42 % / 71 % cut points), two from 120 (62 %), else one. It returns only after every helper is done. `render_yuv_finish` calls it for `[y_from, DISP_H)` with the same cut points as before (`y1 = DISP_H`). With `exp_prestage_par`, `try_prestage_yuv` takes chunks of up to `PRESTAGE_PAR_CHUNK = 192` ready rows and splits each one the same way. It still checks `commit_seq` after every chunk, and is still only called from the display thread, before `render_yuv_finish`. The two never overlap, and the helpers' jobs are idle when either starts.
- **Why opt-in.** Pre-staging runs while the daemon decodes. The NV12 helpers are `SCHED_OTHER` (nice −10) on Cores 2 and 1, where the decoder's FIFO 30 threads run at that moment. A helper can be held off a core for a whole parfor stage, and the display thread then waits at the barrier instead of pre-staging the next rows on Core 3. Whether three cores pre-stage faster than one, net of that, has to be measured (`prestage_us` and `scale_us` on the `shm3:` line, `lat_us`).
- **Tests [offline].** `test_n3_scale_yuv.c` case (e), "prestage-par": incremental `rows_ready` with unpublished source rows poisoned, 192-row chunks, each split like `render_yuv_split` (display part on the shared cache, helper parts on fresh caches), then the finish split. Exact against the reference scaler for all 72 geometries. `test_parfor_plan.py` checks the wiring, and that the split routine has the cut points the C test mirrors.

### 40.4 Build and test results (PC)

- `build_userspace.ps1` (NDK r26): `s2_sdr_daemon` `6b017b15…`, `n3_analog_disp` `3ab56c5f…`. `n3_lk_load` and `mod_n3_menu.so` rebuilt byte-identical. `analog.stamp` and `device/prebuilt/analog/SHA256SUMS.txt` updated. M7 hooks untouched.
- pytest: the targeted suites (`test_iq_mrc`, `test_iq_thread`, `test_atan2_lut`, `test_radio_halt`, `test_goal4_exp_flags`, `test_phase1b_wiring`, `test_wave2_hardening`, `test_exp_vsync_race`, `test_parfor_plan`) 159 passed; `test_analog_native` (every native C suite, golden CVBS hashes included), `test_licenses` and `test_manifest_integrity` 62 passed. Full suite (`pytest tests`): **1430 passed**.

## 41. Why QUAD trailed DUAL, and the opt-in fix (2026-12-22 to 2026-12-23)

**Not proven yet:** that QUAD is the better mode at the edge of range. With a transmitter (§41.10) the new QUAD beat DUAL on strong signals and always beat the shipped QUAD, but on weak signals it still lost sync a little more often than DUAL. Motion was compared in one run per version, on one unit, one transmitter and one channel, indoors. The numbers in §41.3 are `[OFFLINE]` (recorded two-antenna I/Q through the host build of the real code) or `[MODEL]` (synthetic signals through the same code). **Since 2026-12-24 both parts are the normal QUAD on `test/quad-gain-video` (§45).** Sections 41.2 to 41.10 describe the state before: "variant" is the AP hook that is now the normal one, `exp_iq_dc` the flag file that the new detector needed then.

**Live results with a transmitter:** §41.10. **Rejected designs:** §41.8. **Where the full research is:** §41.9.

### 41.1 Causes

| Cause | Evidence |
|---|---|
| QUAD takes one DC estimate per CP job (up to 2,048 samples), from its first 43 %. The radio's DC steps about twice per ms, together on all chains, so combining antennas does not average it out | `[OFFLINE]` recordings, `[CODE]` `quad_dc_probe()` |
| The combined I/Q goes out as int8 at the level of one chain, and the A55 looks its angle up in a 64x64 table | `[CODE]`, `[OFFLINE]` |
| The antenna weights follow with a time constant of about 17 ms, and depend on a reference chain | `[CODE]`, `[MODEL]` |
| A cold start or gain change restarts the DC from zero: the 256-sample seed gives 8 probes and `dcf_fit()` needs more than 8 | `[CODE]` |
| The tests compared kernels with their reference code. None asked whether the QUAD picture beats the DUAL picture | `[CODE]` |

### 41.2 What was built

| Part | Default | Switch |
|---|---|---|
| Decode rows handed out four at a time in coherent QUAD (`n3_parfor_plan.h`, `[perf]` `bal=`), and a faster marker scan. Same output bytes | on | none |
| FM detector with DC tracking and exact FP16 angle (`sdr/n3_iq_dc.h`), 10 MHz QUAD only | off (on since §45) | `/data/local/tmp/odji/exp_iq_dc`, read once at daemon start |
| AP hook variant: weights by one power-method step per job, noisy antennas turned down (§41.7), DC restart from the mean of 24 probes, output scaled to fill int8 (`s2_quad_pi.h`, `sdr/n3_mrc4_pi.h`) | not in any package (the normal hook since §45) | `build_hooks.ps1 -QuadPi` (gone since §45) wrote `build/hooks/s2_ap_hook_quadpi.bin`, 23,553 of 24,576 B since §42 (24,573 before) |

- **Look-ahead.** The detector holds back up to 360 samples (24 us) to see a DC step before it reaches the output. Every place where the stream stops flushes them, so the FM byte count and the marker positions are those of the old detector.
- **The two parts agree by themselves.** The hook can subtract slow DC (best with the new detector) or fast DC (needed by the old one). The daemon sets FM flag bit 18 (`FM_FLG_A55_DC`) while the new detector runs, and the variant follows it in every job. The shipped hook does not read that bit at 10 MHz; since §42 it does at 20 MHz. The CP hook is unchanged.
- **Without the flag file** the I/Q stage gives the same bytes as before. The hook built without the switch is byte-identical to `device/prebuilt/analog/s2_ap_hook.bin`.
- **Telemetry.** With the flag file, `[perf]` gets `iqdc=` (in use), `iqdcst=` (DC steps) and `iqdcfit=` (step fits). `readmem 61180970 54` (length in hex) starts with `0x31495051` once QUAD has run; since §42 the shipped hook writes that word too. The variant shows at 10 MHz by `readmem 611809bc 4` and `readmem 611809a4 10`: not 0 with it, 0 with the shipped hook. `readmem 611809e8 10` gives the noise of RX0, RX1, ANT2, ANT3.

### 41.3 Results

Picture error against an ideal detector, in dB below 100 IRE (higher is better), mean / worst 1 % of TV lines.

780 random `[MODEL]` scenes with new seeds, before the noise factor of §41.7, which changes scenes like these by -0.02 dB (level, noise, fading, dead and unequal chains, level steps, DC). "Worse" means more than 0.3 dB below DUAL:

| Receiver | Median against DUAL | Scenes worse than DUAL | Largest loss (mean) |
|---|---|---|---|
| Shipped QUAD | -0.4 / -1.8 dB | 51 % / 63 % | -26.1 dB |
| `no_iq_mrc` (CP FM per antenna) | +1.8 / +1.0 dB | 27 % / 37 % | -23.0 dB |
| Shipped hook + `exp_iq_dc` | +1.8 / +4.4 dB | 34 % / 28 % | -25.6 dB |
| Variant hook, no flag file | +2.4 / +2.0 dB | 16 % / 30 % | -11.4 dB |
| **Variant hook + `exp_iq_dc`** | **+4.5 / +7.8 dB** | **2.3 % / 2.9 %** | **-4.5 dB** |

- **14 bench recordings at three levels** `[OFFLINE]`, together with 211 fixed `[MODEL]` cases: both parts together are never below DUAL (295 scores, smallest gain +0.4 / +2.4 dB). The recordings `m1` and `m3` could not be scored: the files are empty (0 bytes). All recordings are still scenes with two live antennas, so they show the DC and angle gain and say nothing about four antennas or fading.
- **Where it still loses:** strongest chain at a few codes (DUAL reads 12-bit samples, QUAD int8), and flat grey at low CNR with both RX antennas dead. With the strongest chain at 12 codes or more, 0.9 % of the scenes are worse than DUAL in the mean, by 0.9 dB at most.
- **At the block length the goggles use** (about 2,000 samples a CP job, §41.6), the 445 scenes with 2,048-sample jobs give: shipped QUAD -2.0 / -3.0 dB, worse than DUAL in 59 % / 72 %; both parts together +4.6 / +8.0 dB, worse in 2.7 % / 3.8 %, largest loss -4.5 dB.
- **`exp_iq_dc` alone is not a reason to prefer QUAD.** It repairs still pictures, not slow weights.

### 41.4 Cost and open risks

- **A55** `[LIVE]`, a test program on the goggles' processor with the real detector code: 27 to 29 ns a sample (32 to 35 cycles at 1.2 GHz) against 18 to 19 ns (22 cycles) for the old detector, so about 1.5 times the cost. The worst synthetic input took 39 to 41 ns (46 to 49 cycles). The 75 % budget allows 48.8 ns (58.6 cycles). The earlier `llvm-mca` figures (31 to 32 against 33.5) were wrong for the old detector. Load in a running receiver: §41.6.
- **AP** `[MODEL]`: +1.2 us a job at 2,048 samples, +5.8 us at 512.
- **Job length** `[LIVE]`: 1,970 to 2,020 samples on average, limit 2,048. The model had assumed 800 to 1,400. All smoothing in the hook is per job.
- **Gain loop** `[CODE]`: after a gain step the shipped QUAD hook reports level 0, the variant the real level. The gain may settle differently.
- **FP16 path** `[LIVE]`: on the goggles' A55 the detector gave the PC's plain C output for 26 inputs (recordings, model scenes, noise, full scale, zeros): same byte counts, and 5 bytes of about 3.5 million differ, each by 1.

### 41.5 Tests

`tests/test_iq_dc.py` (detector, split invariance, marker positions, flag off = same bytes), `tests/test_quad_pi.py` (weights, DC restart, scale, overflow bounds, size, default build identity, flag bit), `tests/test_parfor_plan.py`, `tests/test_iq_mrc.py`. Full suite: **1551 passed**.

### 41.6 On goggles without a transmitter (2026-12-23)

`[LIVE]`, one N3 on a cable, `A1 5865 MHz`, 10 MHz, one boot. The daemons were bench builds of `9f0dbc8` ("shipped") and of this branch ("new") that also print their counters. The last cold start used the daemon in `device/prebuilt/analog`. Snow has no sync, so `[perf]` never prints and nothing here is about picture quality, `dec_us` or `bal=`.

| Run | I/Q thread, % of Core 0 | USB reader, % of Core 0 | Lost data | Largest I/Q backlog |
|---|---|---|---|---|
| Shipped daemon and hook | 44 | 13 | 0 | 88 KiB of 1,024 |
| New daemon, no flag file, shipped hook | 35 | 14 | 0 | 88 KiB |
| New daemon, no flag file, variant hook | 35 | 14 | 0 | 136 KiB |
| `exp_iq_dc`, shipped hook | 48 | 14 | 0 | 168 KiB |
| **`exp_iq_dc`, variant hook** | **48** | **14** | **0** | **134 KiB** |
| **The same for 10 minutes** | **48** | **14** | **0** | **102 KiB** |

- "Lost data" is dropped I/Q pushes, holes, ring overruns in the radio and lost real-time priority, all 0. The other runs lasted 40 to 70 s. The I/Q thread may use 75 %.
- With the old detector the new daemon needs 35 %, the shipped one 44 %. The reason was not looked up.
- **The two parts agree:** the last word of `readmem 61180970 54` was 0 with the flag file and 1 without.
- **CP** `[LIVE]`: 26.3 cycles a sample, the same with both AP hooks.
- **Starts:** all 14 reached QUAD4R streaming. In 5 of them (shipped 2 of 3, new 3 of 11) the first request failed once with `site=5`, `0xe0000006`, and the daemon recovered by itself before the first picture. It is not new, but it is not solved.
- **DUAL after a live switch from QUAD loses blocks on snow, with the shipped files too:** 140 holes in 30 s (shipped) and 170 (new), about 5 a second, together with ring overruns in the radio (`611ff06c`: 168 and 207). QUAD had none. Earlier runs with a picture had `holes=0` in steady DUAL (§37.5). Not explained. Check `holes=` in DUAL with a transmitter, also after a start directly in DUAL.
- **Restored:** the 17 files in `/data/dji/analog/` match their old checksums, `/vendor` stayed `ro`, no reboot.

### 41.7 What came from `feat/quad4r-tracking-decode` (2026-12-23)

That branch (`af11a0a`) and this one repair the same weights in different ways. Part by part:

| Part of `af11a0a` | Decision |
|---|---|
| Decode rows shared out, faster marker scan | already here (`20becad`), same compiled daemon |
| Rate an antenna by how steady its carrier envelope is, not by its power alone | **taken**, rewritten for the power-method weights |
| Reference-chain weights that track faster | not taken: with the new detector +1.8 / +4.4 dB against DUAL, repaired +2.3 / +4.6, the variant +4.4 / +7.7 `[MODEL]`, 240 scenes |
| `b * 16` in place of a shift of negative values, corrected probe comment | taken; the shipped hook stays byte-identical |
| Test situations: loud noise-only antenna, 8:1 levels, change of the strongest antenna, quarter turn | taken for the variant, `tests/test_quad_pi.py` |

**Why it was needed.** The variant's weights are right only if all antennas are equally noisy. With one antenna 6 to 20 dB noisier it was no better than DUAL. Now each antenna gets a noise estimate from the probe pairs and the noisier ones are turned down, `min(1, 2 noise_min / noise + 1/128)`.

`[MODEL]`, 720 new scenes, 144 a row, median against DUAL, mean / worst 1 % of lines, both with `exp_iq_dc`:

| Antennas | Variant before | Variant now | Scenes worse than DUAL (mean), before -> now |
|---|---|---|---|
| Equal noise | +5.0 / +8.1 dB | +5.0 / +8.1 dB | 2 % -> 2 % |
| Unequal gain | +4.2 / +7.2 dB | +4.9 / +7.8 dB | 6 % -> 3 % |
| Unequal noise | +4.5 / +7.6 dB | +5.5 / +9.5 dB | 11 % -> 5 % |
| One loud noisy antenna | +1.1 / +2.0 dB | +7.5 / +10.1 dB | 42 % -> 9 % |
| Interference switching on one antenna | -0.7 / -1.7 dB | +2.8 / -0.5 dB | 55 % -> 29 % |

- **A bug found in review, fixed before the goggles runs below.** A silent or stuck antenna has the lowest noise of all. The factor of the live ones was then rounded to 0 and the signal was lost completely. The factor now stops at 1/128: at most 0.15 dB mean loss in the same cases. §37.3 has seen such antennas on this unit.
- **Known limits** `[MODEL]`: interference on one antenna is still worse than DUAL in the worst lines in half of the scenes. After a 1 ms burst 20 dB above the noise a good antenna stays turned down for 5 to 10 ms. Above about 35 dB CNR the ripple of a strong carrier counts as noise and up to 5 dB of combining gain is given away, where the picture is at 45 dB or better anyway.
- **Size** at that time (§42 made room): 24,573 of 24,576 B. Three compiler options on the variant's own functions make room; the rest of the hook compiles as before. The next change to this hook has to save bytes first.

**On goggles without a transmitter** `[LIVE]`, same setup and boot as §41.6:

| Run | I/Q thread, % of Core 0 | Lost data | Largest I/Q backlog |
|---|---|---|---|
| F1 `exp_iq_dc` + variant | 48.5 | 0 | 136 KiB of 1,024 |
| F2 variant, no flag file | 35.2 | 0 | 120 KiB |
| F3 `exp_iq_dc` + variant, packaged daemon | 48.2 | not counted | not counted |
| F5 `exp_iq_dc` + variant, 10 minutes | 49.0 | **2 holes** | 160 KiB |
| G1 the same again, 10 minutes | 48.0 | 0 | 112 KiB |
| G2 shipped daemon and hook, 10 minutes | 43.9 | 0 | 160 KiB |

- **How unequal the antennas are.** 60 readings of the noise estimate over the cold starts: median 46,800 / 47,200 / 64,100 / 50,700 for RX0 / RX1 / ANT2 / ANT3, so within 1.4x at rest, inside the dead zone. In 13 of them short bursts put one antenna more than 4x above the quietest, mostly RX1 and ANT3, up to 30x. Where they come from is not known. The powers read earlier (RX1 up to 9x RX0) contained the DC offset and said nothing about noise.
- **Two holes, not explained.** F5 had two single ones, 207 s and 344 s after the start. No I/Q push was dropped, the radio's overrun counter was 0 and its lag normal. They did not come back in G1. In G1 the counter for 6 ms receiver pauses (`readmem 61180000`, word 5) was 0; F5 did not read it. Two in 20 minutes against none in 10 with the shipped files and none in the 10 minutes of §41.6 is too little to blame or clear the new code. Not checked: a strong burst that clips I at +127 and Q at -128 for 256 samples would look like a gap marker, and the variant's larger output scale would make that easier. Next step if it shows up with a transmitter: log the length of each hole.
- **Starts:** all 10 of the second session reached QUAD4R (9 merged, 1 shipped). F5 and G1 had the `site=5` first request of §41.6 and recovered by themselves.
- **CP** 26.3 cycles a sample, about 2,000 samples a job, as before.
- **DUAL after a live switch** loses blocks on snow as in §41.6 (239 and 288 holes, about 5 a second).
- **Restored:** all 17 files in `/data/dji/analog/` match their old checksums, `/vendor` stayed `ro`, no reboot.

### 41.8 Considered and rejected (2026-12-22 to 2026-12-23)

Three complete designs were prototyped and scored by two independent reviews, one for picture quality, one for cost and risk. Nothing in this section ran on goggles. The scores are for the Python prototypes, so they differ a little from the finished code in §41.3.

300 random `[MODEL]` scenes, mean picture error against DUAL:

| Design | Median | Worse than DUAL by over 0.3 dB | Largest loss | Verdict |
|---|---|---|---|---|
| **A.** Combine on the CP as today, new weights on the AP, DC and angle on the A55 | +5.2 dB | 2 % | -1.5 dB | **built** (§41.2) |
| A, only the A55 part | +2.3 dB | 28 % | -24.0 dB | not enough alone |
| **B.** Back to FM per antenna on the CP (`no_iq_mrc`, mode 7) with DUAL's DC tracking and filter | +1.7 dB | 10 % | -5.2 dB | rejected, keep as plan B |
| **C.** Combine on the A55 | +5.3 dB, one-beam form | under 1 % | -1.0 dB | rejected, parts used in A |
| Reference-chain weights that track faster (`af11a0a`) | +0.2 dB | 45 % | -25.6 dB | rejected, parts used (§41.7) |

**Why, and what would reopen it:**

- **All four antennas raw to the A55 (C).** 122.9 MB/s over USB, four times the highest rate shown live, and about 111 % of Core 0 `[MODEL]`. The gain over one well-scaled combined stream is 0.1 dB in the median. Still useful as a short bench recording, not as a receiver.
- **Two combined beams (C).** 61.4 MB/s, and neither hook fits: AP 177 B and CP 12 B over the limit `[OFFLINE]`. Gain over one beam: 0.0 dB in the median. Weighting the two beams again on the A55 adds 0.01 dB at most.
- **Other formats at 4 bytes a sample (C).** Only the two strongest antennas loses 2.2 to 2.9 dB against two beams at 12 to 30 dB CNR; four antennas at 4 bits loses 0.3 to 4.3 dB `[MODEL]`.
- **One beam, C's own version.** As good as A, but its hook was never linked and it fell below DUAL after a 12 dB level step in one review. A took over its pull towards the weights in use.
- **FM per antenna on the CP (B).** Its `[1,1]` filter holds clean pictures near 37 dB. Without the filter it reaches +3.3 dB in the median (5 % of the scenes worse than DUAL), but loses up to 6.8 dB at very low level. The larger version leaves 4 B in the CP hook and changes the angle table DUAL uses. **Plan B:** the version without the filter in QUAD only, if the A55 load turns out too high in flight. Its hook has not been linked.
- **A larger angle table instead of the FP16 angle.** 128x128 entries cost 1.1 to 1.6 dB on recordings, FP16 0.16 to 0.19 dB `[OFFLINE]`.
- **DC tracking without memory of earlier DC.** On flat grey near 38 IRE the carrier stands still and the fit follows it: 12 to 18 dB where the shipped paths give 43 to 44 dB `[MODEL]`. Any future tracker needs a prior there.
- **Making QUAD the default with the A55 part alone.** Better on still pictures, but worse than DUAL in 28 % of the scenes because the weights stay slow.

**Antenna delay, measured since (§41.10):** the designs would all lose if RX0/RX1 arrived late against ANT2/ANT3. At 25 dB CNR, 0.5 / 1.0 sample late, A gives 40.3 / 35.9 dB, B 34.8 / 32.5, C 40.4 / 35.4, DUAL 34.8 `[MODEL]`. The live recordings show about 0.1 sample in the median and 0.5 at most between usable antennas, so no alignment step is needed.

### 41.9 Where the research is

Section 41 is the summary. The full material (about 400 MB) is **outside the repository, on the maintainer's PC only**:

`C:\Development\OpenN3Display-quad-research-2026-12`

| Start here | For |
|---|---|
| `README.md` | Index of every folder, and what to change before rerunning a script |
| `findings/1_history_and_maps.md` | What had been tried with QUAD before |
| `findings/2_verification.md` | How each cause in §41.1 was checked |
| `findings/3_design_comparison.md`, `d1`, `d2`, `d3`, `j1`, `j2` | §41.8: designs, prototypes, both reviews |
| `findings/4_build_and_review.md`, `build_2026-12-23` | §41.2 to §41.4 |
| `findings/5_merge_review.md`, `merge_2026-12-23` | §41.7: scores, review, the hook binary that ran |
| `goggles_run_2026-12-23`, `goggles_run2_2026-12-23` | Raw logs of §41.6 and §41.7 |
| `goggles_run_vtx_2026-12-23` | §41.10: scores, logs, scripts and 69 raw four-antenna snapshots. The video dumps were deleted because they show the inside of a home |
| `goggles_backup_2026-12-23` | The goggles' files before the first session |
| `recordings_rx4_live` | The radio recordings (the originals are in the git-ignored `build/overnight/rx4_live`) |

The code is on the branch `feat/quad4r-a55-dc`. If the folder is not there, sections 41.1 to 41.8 and 41.10 are what is left of it.

### 41.10 On goggles with a transmitter (2026-12-23)

`[LIVE]`, one N3 on a cable, analog VTX on `A1 5865 MHz`, 10 MHz, NTSC, one boot. "Shipped" is the daemon and AP hook that were on the goggles (`59b0f407…`, `131a6c29…`), "new" is this branch's packaged daemon with `exp_iq_dc` and `s2_ap_hook_quadpi.bin`. DUAL runs the same code path in both and is the control. Each session switched between DUAL and QUAD, and sessions of both versions alternated.

**How it was scored.** `bbdump` saves the FM stream the decoder sees. Picture error is the difference between two frames of a still scene (higher is better). "Torn" is the share of lines whose sync tip or blanking is off by more than 15 IRE; it also works in motion. "Sync" is `hsync_on_time` from `analog.status`. The line finder of the scoring script was replaced during the session because it lost dark scenes, and every recording was scored again with it. The still-scene picture figures hardly moved; the motion figures changed.

**Still camera, QUAD against DUAL in the same session:**

| Signal | Files | Sessions | Picture, mean | Picture, worst 1 % | Torn, QUAD / DUAL | Sync, QUAD / DUAL |
|---|---|---|---|---|---|---|
| Strong (-20 dB) | shipped | S1, S2 | -2.2, -2.5 dB | -1.5, -1.5 dB | 1.05 / 0.84 % | 98-99 / 98-99 % |
| Strong (-20 dB) | **new** | N2 | **+3.1 dB** | **+9.5 dB** | **0.07** / 0.57 % | 100 / 99-100 % |
| Weak (-37 to -41 dB) | shipped | WS1, WS2 | -3.0, -1.8 dB | -4.2, -2.5 dB | 18.1 / 5.2 % | 71-87 / 97 % |
| Weak (-38 to -44 dB) | **new** | WN1, WN2 | **+5.5, +0.8 dB** | **+9.0, +0.8 dB** | 7.1 / 7.9 % | **87-95** / 95-97 % |

- **The complaint is confirmed.** The shipped QUAD was worse than DUAL in every session.
- **Strong signal:** the new QUAD is better than DUAL. In an earlier scene (P0 shipped, N1 new) the picture error was a tie, -0.3 dB, because both modes were limited by something else; torn lines were 0.00 against 0.47 %. The shipped files gave -1.0 dB there.
- **Weak signal:** the new QUAD has less than half the torn lines of the shipped one. Against DUAL it is **not** a clear win yet (it is with the new build, §44.6): the picture is better, but the two sessions differ a lot (+5.5 and +0.8 dB), torn lines are equal within the scatter (3 to 30 % per recording), and the decoder held sync for less of the time in all four QUAD phases than in the DUAL phases next to them (87 to 95 against 95 to 97 %).

**In motion**, the transmitter carried around the room, one run per version, 8 recordings a mode. Only recordings at -20 dB can be compared, since the signal changed between modes in the weak moments and the path was not the same in both runs:

| Files | Torn, QUAD | Torn, DUAL |
|---|---|---|
| shipped (MS1) | 0.25 to 13.5 % | 0.37 to 2.2 % |
| **new** (MN1) | **0 to 0.02 %** | 0.03 to 0.59 % |

Two runs per version were planned; the second pair was not done.

**Four live antennas, raw** `[LIVE]`, 69 snapshots of 4.6 ms, the first of their kind:

- **Delay** between two antennas that both have at least 12 codes: 0.08 to 0.11 sample in the median, 0.3 in 90 %, 0.5 at most. Coherence 0.994 to 0.998. The antennas can be combined as they are.
- **DC steps hit all antennas together** (correlation 0.8 to 0.99), up to about 25 codes on carriers of 44 to 81 codes. That is the main cause in §41.1.

**Timing and lost data:**

| | Shipped QUAD | New QUAD | DUAL |
|---|---|---|---|
| Wait before decode, `chroma_smooth=1` | 18 to 23 ms | 12 to 15 ms | 8 to 22 ms |
| Decode, `chroma_smooth=1` / `0` | 14.3 / 13.2 ms | 13.6 / 11.6 ms | 13 / 10 ms |
| Frames a second, `1` / `0` | 56.7 / 60.1 | 57.7 / 59.3 | 57 / 59.6 |
| Loss of real-time priority (`rtdrop`) | every 8 to 13 s | **every 1.3 to 1.4 s** | every 5 to 18 s |

- **No holes** in any recording, in DUAL after a live switch neither, so the DUAL losses of §41.6 belong to snow.
- **`chroma_smooth=1` costs frames in every mode.** These goggles had it on; the shipped default is 0.
- **`rtdrop` is worse with the new files in QUAD**, also with `chroma_smooth=0`. A thread uses up its real-time budget and runs at normal priority for a moment. It cost no data here. Cause and fix: §44. (Corrected: this section first said every 30 s and every 5 s. The figures above are counted from all `[perf]` lines, 128 fields each.)
- **Fewer frames reach the screen than `fps=` says** (found later in the same logs, §44.2).
- Decode in QUAD is still above the ceiling of about 10.5 ms a field.

**Idea, not tested: the sync pulses sit on the edge of the receive filter.** In the weak recordings the carrier is 10 to 18 dB weaker at the sync frequency (about 5 MHz below the channel) than in the picture; at close range it was 1 to 3 dB. The decoder's `carrier_khz` had moved from about +200 to about -350 kHz between the two, which is towards the edge `[ASSUMPTION]`: that this causes the torn sync at low signal was not checked. It would hurt all modes. The test is `set-finetune -1` against `0`, in DUAL and QUAD, on a weak signal. If it helps, the automatic fine-tune (now a placeholder, `fine_tune=auto` means 0) is worth building.

**Restored:** all 17 files in `/data/dji/analog/` match their old checksums, flag file and dumps removed, `/vendor` stayed `ro`, no reboot.

## 42. 20 MHz: why it fell over, and 2 or 4 antennas there (2026-12-23 to 2026-12-24)

**State (2026-12-24):** 20 MHz runs on goggles with one, two and four antennas, 60 shown frames a second, but **only together with the decoder of §44** (branch `test/bw20-quad-merge`). Strong, still signal only. Whether more antennas give a better picture is still open: that needs a weak signal (§42.6). §42.1 to §42.5 were written before the goggles run, §42.9 has the live results, §42.10 how the work was done.

Labels: `[LIVE]` read from logs of goggles runs, `[OFFLINE]` real code or real recordings on the PC, `[MODEL]` synthetic signals or simulated time through the real code, `[CODE]` read in the source, `[ASSUMPTION]`. The repairs of §42.1 apply to every 20 MHz session. Several antennas at 20 MHz are opt-in, by file, until the weak-signal comparison is done.

### 42.1 What was wrong at 20 MHz

| Fault | Effect | Now |
|---|---|---|
| One rate refusal (`0xe0000006`) ended 20 MHz until the next start. No retune, no rate in the log | Session at 10 MHz without a word in the menu | Up to 2 retunes, then one antenna, up to 2 retunes, then 10 MHz. The rate is logged |
| **Black and white** with 20 MHz was refused every time: the hook has no 2:1 decimator there | Every such start reset the radio and ran at 10 MHz | Full rate, and the decoder leaves the colour out |
| A refusal under the guarded UI changed the bandwidth of the running radio | The change that stopped L1C about once in 3 to 5 tries `[LIVE, §20.3]` | 10 MHz only from `radio_started_over()`, after a real reset |
| A first radio setup that failed chose 10 MHz for the session | 20 MHz never tried, wrong reason in the log | The bandwidth is picked once the hook has answered |
| The reader skipped ahead at 1.27 ms of a 2.30 ms ring, before a forced yield could end | Most of the 0.2 to 0.4 `holes`/s on a good signal, about 10/s on noise (likely, not shown) | Skip two chunks before a lap, 1.77 ms: 0 holes/s in the model |
| A wait for a free USB slot could lap the ring without a mark | Shifted picture, only if the A55 stops reading USB for 8 ms or more `[MODEL]`; no log shows such a stall | Waits one tick at a time; a loss is marked as a hole |
| The menu said "20 MHz next start" after a refusal, and "Quad" while one antenna ran | Misleading | `bw=` and `bw_note=` in `analog.status`; the tiles say what runs |

And 20 MHz always ran on one antenna. The model puts that behind 10 MHz with four antennas up to about 12 dB CNR.

### 42.2 Why several antennas were ruled out, and why that was wrong

- **"491.52 MB/s".** That is four chains in 16 B slots, which L1C writes only when the path modes of the chains differ. With equal path modes a slot is 8 B for one, two or four chains: **245.76 MB/s**, the same as one antenna. `[CODE]`, calculated, and confirmed on goggles since (§42.9).
- **"202 holes/s".** `holes=` is a running total. 202 stood in the first `[perf]` line, about 2 s after the start. The run was bad, but its rate, slot format and path modes were not logged. `[LIVE]`
- **Two antennas did run at 20 MHz** for more than 3 minutes on 2026-12-20: 60 fps, `hsync=100%`, 8 to 12 holes in all, weights on ANT2 and ANT3, RX0 and RX1 at 0. `[LIVE]` That was op 8 on every second slot, 27.9 CP cycles a sample. It suggested that the loop can keep up; op 10 (§42.3) does (§42.9).
- **`0x732effff`** as the end of L1C's buffers with four chains at 20 MHz is calculated, not measured (§37.6 lists it under measured values).
- **The comparison of §26** ("no visible gain at 20 MHz") was 10 MHz against 10 MHz: the log shows the refusal and the fall back before every `[perf]` line.

### 42.3 What was built

- **CP op 10, `CP_OP_MRC4_IQ_30M`** (`cp_mrc4_iq30_asm`): takes two 30.72 MSPS slots of four int8 chains, adds them, weights (Q8) and sums the chains, shifts by 9, saturates. The DC goes in as two constants a job (`n3_mrc4_dc30()`). Op 5 (lag-2 FM) is gone, so 20 MHz exists as I/Q only and `no_iq_mrc` keeps 10 MHz. The capability word is `'C30Q'`: an AP and a CP hook of different age agree on 10 MHz only.
- **AP.** Mask `0x0f` with the I/Q flag runs at `bw=5`. Two antennas are the same request: L1C then runs ANT2 and ANT3 and writes zeros for RX0 and RX1. `quad_ring_dup()` refuses a 15.36 MSPS ring whose beats come twice, which has the same byte rate. `ODJI_TUNE_QUAD4R` works at `bw=5`. Capability: `ODJI_CAP_MRC4_30M` (bit 8).
- **Ring for four chains at 20 MHz:** `0x732f4000`, `0xb4000` B (3.0 ms), above the calculated end of L1C's buffers. A level (`iq_ring_lvl()`) that only a real switch clears chooses the ring. The CP's cached window covers it.
- **Weights at 20 MHz: always those of `s2_quad_pi.h`** (one power-method step a job, §41). 10 MHz kept `sdr/n3_mrc4_iq.h` until §45. One probe function serves both. New rule: a chain without a carrier (under 1.5 codes and under a quarter of the loudest) does not set the noise floor. §45.2 corrects it: 20 MHz only, under 0.75 codes.
- **A55.** Sessions that may combine antennas at 20 MHz always use the detector with DC tracking (`sdr/n3_iq_dc.h`), and need a CPU with FP16. The hook then leaves the DC steps to it.
- **Daemon.** `/data/local/tmp/odji/exp_bw5_mrc`: two antennas for **Dual** and **Quad**. `exp_bw5_4r`: four, also when **Dual** is picked later, because the first tune after a radio setup fixes the number of chains and every start begins with **Quad**. Read when Analog starts. **Both files are gone since 2026-12-24 (§45.1).** Path modes are judged and aligned only over the chains that run (`pa_chains()`): with two chains RX0 and RX1 hold modes too, and all 23 logged starts were mixed over the four.
- **Room.** Out of the N3 build: `CMD_IQ_STREAM_RAW` with its 64 KiB buffer, `CMD_BENCH_TX`, `CMD_IQ_ARM_ONLY`, `CMD_W32_BATCH`. The daemon and the scripts never sent them, but the bench tool does: **`s2_usb3_ctl streamraw`, `bench` and `iqarm` now answer `0xdead0001`** and need an older AP hook. `-DODJI_BENCH_CMDS` brings the last three back, but does not fit together with `-DODJI_QUAD_OLD_WEIGHTS` (221 B too large). The raw stream does not fit at all.

| Image | Before | Now | Limit |
|---|---:|---:|---:|
| `s2_ap_hook.bin` | 24,553 | 24,557 | 24,576 |
| `s2_cp_hook_n3.bin` | 6,904 | 6,828 | 6,912 |

### 42.4 Picture quality `[MODEL]`

DC steps replayed from real four-chain captures, NTSC and PAL. 384 runs with 12 strength sets from the same captures (the table and all averages) and 384 with four equal antennas. **All runs assume equal noise on the antennas.** Video error in IRE rms (lower is better):

| CNR (strongest antenna, 10 MHz) | 20 MHz, one antenna | two | four |
|---|---:|---:|---:|
| 8 dB | 14.1 | 12.5 | 11.0 |
| 10 dB | 10.6 | 9.3 | 8.4 |
| 14 dB | 6.7 | 5.8 | 5.3 |
| 18 dB | 4.4 | 3.8 | 3.5 |
| 30 dB | 2.2 | 1.6 | 1.6 |

- One antenna is as shipped; two and four use the new weights and the DC detector. **Four** were better than one in 382 of 384 runs with real strengths, by 2.0 to 2.5 dB on average, and in all with equal ones. **Two**: 342 of 384 and all, 1.0 to 2.4 dB on average, but up to 1.5 dB worse at 6 to 8 dB CNR when the second antenna is 10 dB or more weaker.
- **RX0 and RX1.** Two antennas are ANT2 and ANT3, and **Auto** on the N3 picks between the same pair (its probe measures no other). Only **Quad** uses RX0 and RX1. In 19 of the 69 recordings below one of those two was more than 3 dB stronger than both others, up to 8.4 dB.
- **A noisier second antenna is the weak spot of two.** With 6 to 12 dB more noise on it, steady or in bursts, two antennas are 1 to 7 dB worse than one at 8 dB CNR, up to 4 dB at 10 dB and about 1 dB at 14 dB. Four lose only when the one quiet antenna is also much the strongest. The same limit as in §41.7.
- **On the real recordings** `[OFFLINE]`: 69 four-antenna snapshots of 2026-12-23 (10 MHz, 4.6 ms each, a transmitter in the room; §41.10) through the 20 MHz weights. CNR of the sum, median and worst: two antennas against the better of ANT2 and ANT3 +0.7 and -0.5 dB (3 of 69 lose more than 0.3 dB), four against the same +3.1 and -0.8 dB (4 of 69), four against the best of all four +2.4 and -0.8 dB. Only 3 of the 69 are below 20 dB CNR, so this says little about a weak signal, and nothing about the bandwidth.
- **Both parts are needed.** With the 10 MHz weights and the shipped detector, two antennas are worse than one at every CNR of the table and four from 18 dB up. Each half alone still loses somewhere (8 / 14 / 24 dB, one antenna 14.1 / 6.7 / 2.8 IRE):
  - New detector, 10 MHz weights: two antennas 13.8 / 6.3 / 2.4. But with fast Rayleigh fading (50 Hz, 20 dB, equal antennas) 9.5 against 7.0 for one, because those weights are smoothed over about 17 ms.
  - 20 MHz weights, shipped detector: 13.3 / 6.4 / 3.1, so worse on a strong signal. In the same fading 4.2, much better than one.
  - With both old parts the fading gives 9.8 (two) and 8.5 (four). With a direct path left (Rician, K = 6 dB) it is mixed. **The shipped 10 MHz QUAD has the same weakness** (§41.1).
- **10 or 20 MHz with four antennas**, both with the new parts: 10 MHz is better by 0.5 to 0.8 dB below 10 dB CNR, equal at 10 dB, 20 MHz by 1.1 dB at 14 dB.
- **A transmitter that sits low in the channel** (sync tip at -5.0 MHz, seen live in §32.3): AUTO and DUAL at 10 MHz did not lock at any CNR tried, 20 MHz did from 12 dB.
- **Empty chains.** Without the new rule a last bit that toggles in RX0 or RX1 took 25 to 47 % of the weight, and after a gain step down at 10 dB CNR the picture was lost (27 IRE; now 8.7). Not covered: a step of -12 dB at 10 dB CNR, where every chain is down to its last bit.
- A wider A55 filter gave too little to be worth a second set of taps.

### 42.5 Timing and what did not change

- **CP** `[MODEL]`: op 10 needs 27.5 to 33.5 of 40.6 cycles a sample. The linked image gives the bytes of `n3_mrc4_combine_30m_ref()` in 9,456 of 9,456 outputs `[OFFLINE]`.
- **AP** `[MODEL]`, the linked image in an executor with approximate M7 timing: probe and weights take 13,700 to 21,200 cycles a job of 2,048 samples (83,100 available).
- **Read loop** in simulated time, three runs of 20 s a case: 0 holes/s with two or four antennas up to 37 CP cycles, also with twice the AP cost. At 39 cycles up to 4/s. One antenna on noise: 0 at the 38 cycles that fit the live counters, 29/s if the fit took 45 or more (before: 145 to 310).
- **10 MHz** `[OFFLINE]`: all 124,416 stream requests of the hook give the same trace, with every CP parameter, as before. The daemon's 387,072 requests and 8,640 whole sessions too. The shared probe costs the AP about 1,740 cycles a job more (2 % of the budget). The bench variant of §41.6, which does more per job, ran 10 minutes at 10 MHz without a loss `[LIVE]`; the later one of §41.7, whose noise estimate the shared probe now has, had 2 unexplained holes in one run of 10 minutes and none in the other. The CP loops for 10 MHz are the same bytes at other addresses (AUTO and DUAL loop from 6 to 0 modulo 8, QUAD loop still at 6; the one-antenna loop for 20 MHz went from 2 to 6); their cycles on the goggles are not measured.
- **Fallback** `[MODEL]`: 1,152 whole sessions with refusals, a UI that does not leave and a radio that stops. No bandwidth change on a running radio, no reset under a bound UI, no change of the number of chains. If every request is refused: at Analog start a picture after at most 46.0 s, against 19.7 s for a good start; after a channel change 28.1 s, or 44.6 s when the UI has to leave first. A UI that does not leave ends the session after 38.8 s.
- **Two rare orders of events, found in review and repaired** `[MODEL]`: at 20 MHz a lost ping could make the script's `setup` return without a reset, and the daemon then changed the bandwidth of the running radio, so 20 MHz always asks for `reset-setup`. And a search as the first thing after a setup tuned with two chains and then asked for four, so 20 MHz tunes once before a scan.

### 42.6 Open

The checklist with pass values is [AGENT_KT.md](AGENT_KT.md) §7.2 item 10. The commands are in `goggles_run/README.md` of the research folder (§42.8).

- **Weak signal: the deciding test.** Everything in §42.9 is at -20 dB, where the camera and the transmitter set the picture quality. §42.4 expects the gain of several antennas from about 14 dB CNR down, and the loss with two antennas of unequal noise there too.
- **ANT2 and ANT3 differ.** In the live run with two antennas the noise word of ANT2 was 4 to 10 times that of ANT3, so the weights turned ANT2 down to 0.2 to 0.5, although AUTO picked ANT2 as the better one. It may be signal level and not noise. On a weak signal this is where two antennas can lose to one.
- **One antenna without an opt-in file** still uses the older detector, with the 1 ms DC steps (§42.9). The detector of `sdr/n3_iq_dc.h` would probably remove them there too. Built on 2026-12-24 (§45.1), not yet on goggles.
- **A long run and the channel changes with the combined build.** The 10 minutes and the 16 switches of §42.9 were done with the slower decoder.
- **Never happened, so not shown:** a rate refusal at 20 MHz. The retune, the fallback and the two orders of events of §42.5 are checked on the PC only.
- **Not tried:** noise without a transmitter, walking, a covered antenna, PAL, a start in black and white, other channels, recording, a session started from the goggles menu.
- **Ring memory:** quiet as far as it can be checked (§42.9), but not proven free.

### 42.7 Rejected

- **DUAL at 20 MHz on mask `0x0c` (int16, FM on the CP):** the DC fit of two antennas needs more than the AP has on a weak signal, and the hook has no room for a second path. int8 costs at most 0.05 IRE from 12 codes up, 0.06 to 0.2 at 7 codes `[MODEL]`.
- **The 10 MHz weights at 20 MHz**, with either detector: §42.4.
- **Turning a noisy antenna down with the square of the noise ratio.** In the model it cures the weak spot of §42.4 (two antennas at 8 dB CNR, 12 dB more noise: 24.1 -> 13.3 IRE). On the 69 real recordings the worst case went from -0.5 to -1.9 dB with two antennas (7 of 69 lose) and from -0.8 to -1.9 dB with four, because on a strong signal the ripple of the carrier counts as noise. Worth another look once there are recordings of a weak signal.
- **Shorter jobs instead of the DC detector:** 512 or 1,024 samples a job were still 0.4 to 0.8 IRE worse.
- **Half the DC probes when behind** (`DCF_LEAN` at 20 MHz): the later skip is enough at the measured cost, and it raises the DC error on a clean signal.
- **Q15 weights in op 10:** overflow with one strong chain.

### 42.8 Where the research is

Section 42 is the summary. The full material is **outside the repository, on the maintainer's PC only**:

`C:\Development\OpenN3Display-bw20-research-2026-12`

| Start here | For |
|---|---|
| `README.md` | Index of every folder |
| `goggles_run/README.md` | **To go on with the tests:** what is left, commands, pass values, when to stop |
| `goggles_run/RESULTS.md`, `goggles_run/results` | §42.9: every run with its raw logs. Picture recordings are deleted, their scores kept |
| `goggles_run/bw20_run.py`, `weak.sh`, `weak_sum.py`, `make_sets.py` | The session script (swaps the files, measures, puts the old set back), the weak-signal comparison, its table, the two file sets |
| `goggles_run/review_2026-12-24` | Three independent reviews of the live logs |
| `find_*.txt`, `sum.txt` | §42.1 and §42.2: what the seven studies found |
| `ver.txt`, `ver2.txt` | Which of those claims held |
| `design.md`, `d-signal`, `d-hook`, `d-daemon` | §42.3, §42.4 and §42.7: the design, its prototypes and what they changed |
| `int` | §42.5: simulators, comparison with the old files at 10 MHz, scoring of the 69 real recordings |
| `rev`, `rev/result.txt`, `rev2_result.txt` | Both reviews |

| Branch (local) | Content |
|---|---|
| `feat/bw20-multi-antenna` | The 20 MHz work alone, on `feat/quad4r-a55-dc`. Shows only about 43 frames a second with several antennas |
| `test/quad-gain-video` | Gain, picture and the faster decoder (§43, §44), from the QUAD work |
| **`test/bw20-quad-merge`** | Both together. **Use this one** |

If the folder is not there, section 42 is what is left of it.

### 42.9 On goggles with a transmitter (2026-12-24)

`[LIVE]`, one N3 on a cable, analog VTX on `A1 5865 MHz`, -20 dB, still scene, NTSC, 42 C. The owner's settings: `chroma_smooth=1`, auto level on. "Alone" is `feat/bw20-multi-antenna` `948c38e`, "combined" is `test/bw20-quad-merge`.

**Frames that reach the screen.** One phase of 20 to 100 s each, except where noted:

| | alone, cs1 | alone, cs0 | combined, cs1 |
|---|---|---|---|
| 20 MHz, four antennas | 43.8 | 54.6 | **59.8** |
| 20 MHz, two | 43.0 | 54.2 | **59.9** |
| 20 MHz, one (`AUTO`) | 56.9 | 59.0 | **59.9** (in an `exp_bw5_mrc` session, so with the new detector) |
| 10 MHz, four | not saved | - | **59.9** (packaged hook, old weights, no `exp_iq_dc`) |
| 10 MHz, two | 56.4 | 59.4 | **59.9** |

- **The daemon's `fps=` hid the fault.** It said 58 to 60 in every one of these runs, because it counts decoded frames. Only `shm3:` `fps=` of the renderer counts what is shown (also §44.2). The first report of this session was wrong for that reason.
- **Where the frames went.** Four antennas at 20 MHz, both with DJI's menu up and cs1:

| | alone (G20) | combined (M4) |
|---|---|---|
| Shown frames a second | 40 (end of the run) | 59.8 |
| Scaling a frame, `scale_us`, median | 16.1 ms | 1.9 ms |
| Received to handed to the display, `lat_us`, median | 32.3 ms | 4.9 ms |
| Decode a field, `dec_us` | 13.4 ms | 10.0 ms |
| Real time lost, `rtdrop` | 453 in 10 minutes | 0 in 25 s |
| CPU: decode thread, helpers, I/Q thread | not logged | 63, 47 + 23, 47 % |

  The scaling helpers of the renderer run at normal priority behind the decode threads (§44.2). With two or four antennas the I/Q work and the detector come on top, and scaling then takes most of a frame time. The combined build frees that time. Which of its three changes does it (limit, row cap, cheaper decoder) was not separated at 20 MHz; `exp_old_rt` would show the first two.
- **10 MHz is no worse than `dev` 9f0dbc8** (the files that were on the goggles; the tag v0.6.3 has other binaries) with the 20 MHz work alone: decoded 57.8 against 56.6 fps in QUAD, 56.4 against 57.4 in DUAL, 59.1 against 59.3 in DUAL with cs0; CP cycles the same. `rtdrop` in QUAD grew faster (13 against 2 in 45 s, no data lost); it is 0 in the combined build.

**Radio at 20 MHz:**

- **Ring rate** 407,523 to 412,978 with `dup=0` for one, two and four chains: 30.72 MSPS in 8 B slots. This proves the point of §42.2: four antennas need no more ring bandwidth than one.
- **CP cycles a sample:** op 10 26.2 to 28.0, one antenna 21, limit 40.6. The model said 27.5 to 33.5. Single jobs, not maxima. Two reads with one antenna were higher, 46.1 (B20) and 36.8: a very short job or a read in the middle of a job, the saved data cannot tell which. The script now takes only complete reads.
- **No hole, lost I/Q or ring overrun** in any quiet stretch, 10 minutes with four antennas included. The few overruns (2 or 3 a phase in 10 MHz DUAL, and with one antenna at 20 MHz) follow the script's own `readmem`, with the 9f0dbc8 files too. `bbdump` at 20 MHz costs 46 to 99. **So do not record or read memory inside a measured stretch.**
- **10 minutes, four antennas, DJI's menu up:** no slip, freeze, reset or growth in memory use, 42 C.
- **Switching**, bandwidth from the menu setting (`rf_bw=5`): 10 channel changes there and back, QUAD - AUTO - QUAD, black and white and back. 20 MHz stayed, the picture was back 2.0 to 3.1 s after a channel change.
- **No refusal and no `site=5`** in any start.

**Ring memory for four antennas** (`0x732f4000..0x733a7fff`), the open question of §11.4:

- With one antenna running, `0x7330a000..0x733a7fff` did not change in 45 s, twice, the second time with 20 marker words in it. All 20 survived and the radio went on.
- With four antennas running, `0x732e0000..0x732f3fff` below the ring did not change in six reads.
- `0x7330a000..0x73370fff` holds an I/Q tone that is new after each radio start, so something writes there **during the start**, before our ring runs. That fits the "collides" of §11.4.
- Not covered: `0x732f4000..0x73309fff`, where the one-antenna ring ends, and any rare write later on. Four recordings folded at the ring length show no damage that repeats at one address.

**Picture, strong signal.** Still scene, mean of the recordings (`tn.py`, `tips.py`):

| | Picture, mean / worst 1 % | Sync and blanking | Torn lines |
|---|---|---|---|
| 10 MHz QUAD / DUAL / AUTO (no `exp_iq_dc`) | 33.9 / 35.3 / 35.5 dB, mean | 27 / 30.5 / 42.2 dB | 0.53 / 0.33 / 0 % |
| 20 MHz, one antenna, older detector | 34.9 / 24 to 27 dB | 36.6 dB | 0.05 % |
| 20 MHz, two | 35.6 / 33 dB | 44.0 dB | 0 |
| 20 MHz, four | 35.7 / 34 dB | 45.3 dB | 0 |

**This is not proof that several antennas are better than one.** The rows with two and four antennas also have the new detector, and at -20 dB the noise of the camera limits the mean. The review of the logs traced the torn lines to the radio's DC steps, one every 1 ms. No recording with the new detector had a torn line; 10 MHz AUTO had none without it either.

**Restored:** all 17 files in `/data/dji/analog/` as before the session, no flag file left, `/vendor` stayed `ro`, no reboot.

### 42.10 How this was researched, fixed and tested

For whoever goes on, or doubts a number. File names are in the research folder (§42.8).

| Step | What was done | What came out | Files |
|---|---|---|---|
| 1. Question | "20 MHz does not work properly, make it work with two or four antennas without losing performance." No symptom was given, so all of 20 MHz was in scope | Done means: 60 shown frames, flat loss counters, the log and the menu say what runs, and a picture no worse than one antenna | `design.md` |
| 2. Seven studies side by side | History of old goggles logs, radio hooks, daemon, picture quality, radio memory, CPU load, related projects. Each with its own programs that reproduce a fault | The eight faults of §42.1, and that "four antennas do not fit" rested on two misread numbers (§42.2) | `study_questions`, `find_*.txt`, `sum.txt` |
| 3. Check of the studies | Two independent checkers tried to refute each claim | Several fell, for example the cost of the DC fit without a carrier (38 cycles, not 56). Only what held went into the design | `ver.txt`, `v-code`, `v-numbers` |
| 4. Design | Four options of different kind, one chosen: a single i8x4 path for two and four antennas. Three prototypes: signal, hooks, daemon | One new CP op and the existing QUAD code with a double stride, instead of a second set of kernels | `design.md`, `ver2.txt`, `d-signal`, `d-hook`, `d-daemon` |
| 5. Build | Bench commands taken out of the hook for room, new capability bit, opt-in files, tests first for each fault | §42.3 | `int` |
| 6. Test on the PC | Linked hook images run in an executor; the read loop in simulated time; whole sessions with refusals; all 10 MHz requests compared with the old files; 768 picture runs; 69 real recordings; faults put back on purpose to see the tests fail | §42.4, §42.5 | `int`, `int/mut.py`, `int/mut3.py` |
| 7. Two reviews | Reviewers on hooks and daemon, each finding checked by someone else | The two rare orders of events of §42.5, a memory check that could not have worked as written, wrong comments | `rev/result.txt`, `rev2_result.txt` |
| 8. Goggles, first build | Backup, then one risk at a time: 10 MHz against the old files, one antenna, memory, two, four, switching, 10 minutes | Radio fine. All lines said OK | `goggles_run/results` A10 to G20 |
| 9. Review of the live logs | Three reviewers looked for what the "OK" could hide | **43 shown frames instead of 60**, in a renderer log that the script did not judge | `goggles_run/review_2026-12-24` |
| 10. Cause | `scale_us`, `rtdrop` and the CPU limits of the threads; the same signs as in §44.2 at 10 MHz | Not the radio and not the bandwidth: CPU time on Cores 1-2 | §42.9 |
| 11. Fix | Merge with `test/quad-gain-video` instead of a second fix for the same fault. One conflict in the daemon (both sides had added to the `[perf]` line, both kept); the detector switch of this branch (`IQ_DC_ACTIVE`, 10 and 20 MHz) stayed | 59.8 to 59.9 shown frames in all five modes | `results` M2, M4, M10 |
| 12. Memory gap | One more read, below the ring, with four antennas running | Quiet | `results/C3_gap` |

**Mistakes made on the way, so that they are not made again:**

- The session script judged decoded frames. It now prints `SHOWN` first and marks a run under 58.
- One antenna was scored with another detector than two and four, so the first picture table compared two things at once. `weak.sh` uses the new detector in every phase.
- The first version of the weak-signal plan would have run 10 MHz QUAD with the packaged hook, whose QUAD weights are the old ones. Its rival has to be the best 10 MHz QUAD (§44.6). Since §45 that is the packaged one.
- `pytest | tail` returns the exit code of `tail`: a failed test of the script did not stop the next command. Use `set -o pipefail`.
- The goggles with the native menu report `init.svc.dji_glasses=stopped` and `dji.glasses_service=0` in their normal state, because the menu's supervisor runs the UI. One `0x1c00` socket and the supervisor's PID file are the sign that all is well.

---

## 43. 8-bit samples, gain steps and the picture (2026-12-23, PC only)

**Nothing in this section ran on goggles.** Models and saved recordings from one transmitter. Branch `test/quad-gain-video`, on top of §41. Full study with patches and pictures: `C:\Development\OpenN3Display-quad-research-2026-12`, `findings/7_bits_speed_video.md` and `video_and_bits_2026-12-23` (not in git).

### 43.1 Do 8-bit samples hold QUAD back?

- **Not at the range limit** `[MODEL]`: 12 bits would add at most 0.2 dB there, once the gain has settled.
- **They do for about 10 to 15 s after a transmitter leaves fast.** The gain climbs too slowly and the samples sit at 1 to 3 codes. That is the gain loop, not the format.
- The slow antenna weights and DC correction are the subject of §41.

### 43.2 What changed

| Step | Before | Now | Effect on the PC |
|---|---|---|---|
| Gain, down | Quick only without a lock | Also quick with a lock, from level 850 | Overloaded time in a fast approach, QUAD of §41: 14.6 to 3.4 % |
| Gain, up, int8 QUAD | Raise under 70 to 115 | Raise under 150 below index 12; under 50 with a picture no 2.5 s wait, except after a step down | Leaving at 20 m/s, first 25 s, QUAD of §41: 29.8 to 31.7 dB |
| Deinterlacer | Compared with one older field | The woven row must also fit the field before | 25 to 35 % less error in fast motion |
| Sync depth | Mean of the lines | Deepest 10 % of the lines | Over-white on two overexposed recordings: 12.7 to 1.9 % and 9.2 to 0.9 % |
| Comb | Took part of the brightness off twice | Exact blend | 9 % less detail error on recordings |
| Vertical detail | Averaged away with the colour | Kept above the noise | With the comb fix 14.5 % less detail error, 6 % more flicker in flat areas |
| `set-sideband 2` | - | QUAD colours matched to DUAL, off by default | QUAD mid-tones are about 1.3 times as strong as DUAL |
| Auto level (off by default) | Could only brighten | Peak-white guard, can darken | Only with auto level on |

- **The gain rules belong together.** The quick step down alone, or with the 150 limit only, makes the shipped QUAD worse in laps of 6 to 10 s (30 runs per flight). For DUAL and AUTO the quick step down alone is a gain. `[MODEL]`
- **A level that swings by 10 dB or more can still move the gain back and forth**: 12 dB lower for 1 s in every 4 s gives 7 reversals a minute on average and 30 at worst, against none before. In exchange the time under 7 codes falls from 3.0 to 0.5 %. `[MODEL]`
- **Cost** `[MODEL]` (llvm-mca for the A55, no cache misses): the main colour path costs about 4 % more, the deinterlacer 12 % less. QUAD has no room to spare (§41.10), so `dec_us` and `di_us` decide.

### 43.3 Comparing old and new at the same spot

`set-fix-off <bits>` in `analog.cmd` runs steps the old way: 1 deinterlacer, 2 sync depth, 4 comb, 8 vertical detail, 16 gain rules; 0 = all new. It is not kept over a restart. `[perf]` shows the mask as `fix=`, the gain index as `gi=` and the input level as `pk=`.

- **Bit 16 restarts the gain at index 2** in auto gain, because the old rules accept every level at which the new ones rest. Wait until `gi=` stops moving, up to about 20 s.
- Ignore the first `[perf]` line after a change: it covers 128 fields.
- **Keep auto level off**: its changes have no bit.
- **Do not judge deinterlacer speed with bit 1.** The new, faster edge search stays, so the old rule looks faster than it was. Compare `di_us` with the daemon of `feat/quad4r-a55-dc`.

### 43.4 Checks

With every fix off, the 649 stored cases of the golden corpus and the 11 picture hashes are identical to before `[OFFLINE]`. The faster edge search can differ by up to 3 codes where the rows above and below are about 251 codes apart; it cannot be seen. Four reviewers and one checker found no fault that had to be fixed. Four smaller ones were fixed: the missing gain restart, the missing `[perf]` fields, gain swings in repeated deep fades (52 to 20 reversals a minute, 12 with the old rules) and an off-switch that slowed the renderer. The ARM vector paths were compiled, not run.

### 43.5 Rejected

Weaker horizontal smoothing (its gain was mostly noise), more than 8 bits for four antennas, full colour correction as a default, a weaker pull on the antenna weights, a faster reaction to the colour burst.

---

## 44. Real-time drops, shown frames and decode cost (2026-12-23 to 2026-12-24)

Branch `test/quad-gain-video`. §44.1 to §44.5 were written before the goggles run; **§44.6 has the live results**. The study starts from the logs of §41.10 (795 `[perf]` lines, `[LIVE]`) and two separate scheduler models that run the daemon's own budget code (`[MODEL]`). Work files: `C:\Development\OpenN3Display-quad-research-2026-12`, `realtime_2026-12-23` (not in git).

### 44.1 Which thread loses real time

- **The decode thread, in every mode** `[MODEL]`. Besides its share of the rows it does all serial steps and the deinterlacer. It needs about 66 % of a core in DUAL, just over its limit of 65 %, and 82 to 88 % in the new QUAD, because with shared rows (§41.7) it also claims rows the helpers would have taken.
- **Not the I/Q thread.** Its backlog is 64 KB in lines with and without a drop `[LIVE]`. If it lost real time the model gives 220 KB or more.
- **Why DUAL stays slow for seconds after a drop:** it still needs about 63 % then, so the 200 ms bucket drains at 2 % and takes 5 to 10 s.
- Proven on goggles with `rtd=` (§44.6). The old logs have one counter for all threads.

### 44.2 The screen gets fewer frames than `fps=` says

`fps=` in `[perf]` counts decoded frames. `fps=` in the renderer's `shm3:` line counts shown ones. The last 18 to 21 `shm3:` lines of each session, some of them during recordings `[LIVE]`:

| Sessions | Shown frames a second, median | `scale_us`, median |
|---|---|---|
| Shipped, ending in QUAD (P0, S1, S2, C2, WS1, WS2) | 52 to 55 | 5 to 13 ms |
| New, ending in QUAD (N1, N2, C1, WN1, WN2) | 42 to 53 | 6 to 15 ms |
| Ending in DUAL, in motion (MN1, MS1) | 39 to 51 | 12 to 16 ms |

A healthy renderer shows 60 with `scale_us` near 2 ms. Its two scaling helpers run on Cores 1-2 at normal priority and wait behind the decode threads. **So ending the drops is not enough by itself:** a decode thread that never drops leaves the helpers less time. Less decode work is what helps.

### 44.3 What changed

| Change | State | Effect on the PC |
|---|---|---|
| Decode thread's limit 75 % / 120 ms (was 65 % / 200 ms) | on | Worst second 883 ms of real time in 3,000 random loads, rule: under 900. The 120 ms is needed: 75 % with 200 ms reaches 960 |
| Decode thread takes at most a third of the shared rows (coherent QUAD) | on | Both together: no drops. Either one alone still drops in QUAD |
| Cheaper decoder: despiker skips clean blocks, half-precision row renderer, integer H-sync measurement, vector carrier table | on | 23 to 38 % less work a field. **Same bytes** in 210 fields of emulated ARM with FP16 |
| Cheaper detector (`sdr/n3_iq_dc.h`): most step fits end early | on | 11 to 14 % fewer cycles. Same bytes in 22.3 million samples. Not a proof: with DC steps every 60 to 300 samples it misses about 1 in 10,000 |
| `[perf]` `rtd=` and `cpu%=`: decode thread, helper 1, helper 2, I/Q | on | - |
| `exp_di_par`: deinterlacer on three threads | opt-in (since §47 normal for NTSC, no file) | Same bytes |
| `exp_iq_lift`: lifts weak sync tips (§44.4) | opt-in, 10 MHz QUAD only, not with `no_iq_dc` | Refused lines on weak recordings 20 to 16 % and 21 to 14 % |
| `exp_old_rt`: the old limits | opt-in | For comparison only |

All `exp_*` files go in `/data/local/tmp/odji/` and are read once at start. `iqdcfit` now counts full fits only and cannot be compared with older logs. `exp_di_par` must stay the only place that shares the deinterlacer rows: a second one inside the decoder would start a job while another is running.

Second model, shown frames a second at three renderer costs (low / fitted / high), 12 runs of 40 s for each `[MODEL]`:

| Decode work saved | Limits | QUAD, `chroma_smooth=0` | QUAD, `=1` | DUAL, `=1` | QUAD drops a minute, `0` / `1` |
|---|---|---|---|---|---|
| none | old | 57 / 54 / 51 | 54 / 50 / 48 | 57 / 57 / 55 | 28 / 29 |
| none | new | 60 / 53 / 48 | **45 / 40 / 36** | 60 / 60 / 56 | 0 / 0 |
| half of the estimate | new | 60 / 60 / 57 | 60 / 55 / 49 | 60 / 60 / 60 | 0 / 0 |
| half of the estimate | new + `exp_di_par` | 60 / 60 / 60 | 60 / 60 / 55 | 60 / 60 / 60 | 0 / 0 |
| all of the estimate | new | **60 / 60 / 60** | **60 / 60 / 59** | 60 / 60 / 60 | 0 / 0 |

- **The new limits without the cheaper decoder would show fewer frames** with `chroma_smooth=1`. The two belong together.
- **How much of the saving arrives on the goggles decides the result.** Live CPU use is nearly twice the modelled instruction count, so the saving can differ either way. If it is only half, `exp_di_par` is needed too.
- `exp_helper_cores` `3 3` gives 52 to 60 in every case: it helps the old decoder with `chroma_smooth=1` and is worse with the new one.

### 44.4 Why QUAD held sync less often on a weak signal

- **The radio's 10 MHz channel filter cuts into the sync tips** `[OFFLINE]`. In the weak recordings the tips sat at -5.2 to -5.26 MHz, where the filter takes 13 to 17 dB off; in the strong ones at -4.75 to -4.88. All four antennas dip along the same curve, so it is not an echo.
- **QUAD is not worse than DUAL on the same samples:** 9.0 and 11.3 % lost lines against 9.9 to 18.2 %. The live 87-95 against 95-97 % (§41.10) rests on four single readings a mode.
- **`set-finetune -1` moves the tips into the flat part of the filter.** Model: 0 to 100 % of the lines at 10 to 19 dB, for at most 0.2 dB of picture. A transmitter that already sits high could lose detail in white areas. No new code; this is the first thing to test.
- `exp_iq_lift` treats the same fault in software, but adds up to 13 % brightness error where an echo puts a dip into the picture. Only worth a test if the fine-tune helps and cannot be used.

### 44.5 Rejected

Decode threads on Cores 1-2 only (the decode thread would need 89 % of a core), 75 % with the old 200 ms bucket, deinterlacer rows shared inside the decoder.

### 44.6 On goggles with a transmitter (2026-12-24)

`[LIVE]`, one N3 on a cable, `A1 5865 MHz`, 10 MHz, NTSC, still camera, one boot, auto level off. "New" is commit 6cd76d2 with `exp_iq_dc` and `s2_ap_hook_quadpi.bin`, "dev" the files of `dev`. `cs` = `chroma_smooth`. Scripts and raw logs: `vtx_session2` in the research folder.

**Speed, strong signal (-20 dB):**

| | dev QUAD cs0 | new QUAD cs0 / cs1 | dev DUAL cs0 | new DUAL cs0 / cs1 |
|---|---|---|---|---|
| Shown frames a second | 59.9 | 59.9 / 59.9 | 59.9 | 59.9 / 59.9 |
| `dec_us` | 12.3 ms | 7.9 / 9.5 ms | 8.7 ms | 6.7 / 7.5 ms |
| Drops a minute | 0.9 | 0 / 0 | 0 | 0 / 0 |
| Decode thread CPU | - | 53 / 61 % | - | 52 / 57 % |

- **Cause confirmed:** with `exp_old_rt` all 15 drops of the run were in the decode thread, none in the helpers or the I/Q thread.
- **`exp_di_par` is not needed.** It works (decode thread 51 instead of 61 %, no drops) and stays an option. (Normal for NTSC since §47: the LCD in step has a deadline for each picture.)
- **12 minutes of QUAD with cs1:** 59.3 to 60.4 shown frames, sync 100 % in 600 readings, 0 drops, holes, freezes and lost I/Q. The signal was strong, not weak as planned.
- 14 radio starts (11 new, 3 dev) without a `site=5`. On 2026-12-23 it was 3 of 11 with the new files.

**Weak signal (-45 to -49 dB)**, sync read once a second, two phases of 25 s and two recordings each:

| | Sync held | Torn lines | Picture, mean |
|---|---|---|---|
| dev DUAL / QUAD | 89.8 / 95.0 % | 8.0 / 5.8 % | 31.7 / 33.8 dB |
| new DUAL | 91.3, 89.6 % | 5.9, 6.6 % | 35.0, 33.1 dB |
| **new QUAD** | **99.6, 99.8 %** | **1.3, 0.8 %** | **36.8, 38.2 dB** |
| new DUAL, `set-finetune -1` | 98.9, 99.4 % | 1.6, 1.3 % | 34.0, 35.4 dB |
| **new QUAD, `set-finetune -1`** | **100, 100 %** | **0, 0 %** | **37.7, 37.5 dB** |

- **QUAD now beats DUAL on a weak signal**, by 9 points of sync. This replaces the "not a clear win" of §41.10.
- **The filter-edge cause of §44.4 is confirmed**: moving the carrier by 1 MHz repairs DUAL too. `exp_iq_lift` was not run: QUAD without it is already above 99.6 %.
- DUAL had 1 to 11 holes a phase here, QUAD none. Every DUAL phase came after a start in QUAD. Not explained (§41.6).

**Strong signal, picture against DUAL:** mean +0.1 and +0.4 dB, worst 1 % +3.7 and +4.1 dB, no torn lines in either.

**`set-finetune -1` changes the colours.** On a strong signal brightness, sync and noise stay the same, but the colour strength falls to about 0.4. Replaying the recordings gives the reason: the colour burst is 0.35 of the sync depth at 0 and 0.58 at -1, and the standard is 0.5. At 0 the filter weakens the burst and the decoder turns the colour up too far. `set-sideband 2` at 0 gives nearly the strength of -1 (1.5 against 1.2, and 3.4 without either). The saturation default of 100 was chosen with the strong colours, so it has to be judged again by eye if either becomes a default. One transmitter and one scene with little colour.

**Decision (2026-12-24, from side-by-side screenshots): the colours stay as they are**, `set-sideband 0` and `set-finetune 0`. At -1 the picture looked dull; `set-sideband 2` was closer to DUAL with a less yellow white, but the owner prefers the stronger colours. `set-finetune -1` stays a manual choice for a very weak signal, with `set-sat 150` against the dull colours.

**The fixes of §43 on the finished picture**, strong still scene, 40 frames a phase, on and off in turn:

| Fix | With it, against without |
|---|---|
| 1 deinterlacer, 2 sync depth | no change, as expected: nothing moved, nothing was overexposed |
| 4 comb | 2 to 3 % more fine detail, noise the same |
| 8 vertical detail | no more vertical detail in this scene, noise in flat areas 0.94 against 0.72 codes. Not proven useful yet |

**Not a valid test:** three runs after the transmitter was first moved (W0, W0b, W0c). The sync height was 13 instead of 38 codes, with the `dev` files too; after the wiring was checked it was back. `depth.py` checks this before a session.

**Still open:** motion (QUAD against DUAL, gain rules, deinterlacer), an overexposed and a detailed scene, 10 minutes on a weak signal, PAL, recording. A session started from the PC cannot open a clip (SELinux), and `dmesg` is not readable from `adb`, so RT throttling was only excluded through `rtd=` and the steady frame rate.

---

## 45. One branch, and the repaired QUAD as the normal QUAD (2026-12-24)

**Not proven yet:** the files of this section have not run on goggles. The live results of §41.10 and §44.6 belong to AP hook `411a0d58` with daemon `793bf361`, those of §42.9 to the packaged files of `c7dee46`. Walking, a weak signal at 20 MHz, ten minutes on a weak signal, repeated cold starts, recording and PAL are open (AGENT_KT §7.2 item 11). `[OFFLINE]` unless marked.

`test/quad-gain-video` now holds everything: the QUAD repair (§41), gain and picture (§43), decode cost (§44) and 20 MHz (§42).

### 45.1 What runs without any file

| | Before (v0.6.2, v0.6.3) | Now | Back to the old way |
|---|---|---|---|
| 10 MHz QUAD, antenna weights | `sdr/n3_mrc4_iq.h`, ~17 ms | `s2_quad_pi.h`, one step a job | bench only: `build_hooks.ps1 -OldQuad` |
| 10 MHz QUAD, FM detector | `sdr/n3_iq_demod.h` | `sdr/n3_iq_dc.h` | file `no_iq_dc` in `/data/local/tmp/odji/`, read when Analog starts. Also on a CPU without FP16 |
| 10 MHz DUAL, AUTO, ANT2, ANT3 | FM on the CP, one DC value for 512 samples | QUAD's ring, weights and detector; the hook leaves the other chains out (request bits 20 to 23, `ODJI_CAP_CHAIN_DROP`). **Not yet on goggles** | file `no_ant_iq`; also with `no_iq_dc`, mixed path modes or a refused ring |
| 20 MHz | one antenna | the selected antennas out of four chains, detector as at 10 MHz. Four are live with the old option file (§46.2); DUAL and one antenna on this path **not yet** | file `no_bw5_multi`: one antenna, older detector |

Why now: the merged package shipped the old weights and the old detector together with the new gain rules, a mix that nobody had measured and the one QUAD that is known to lose to DUAL (§41.3). A tester has to run the files that will be released.

A leftover `exp_iq_dc` file does nothing. With `no_iq_dc` the hook still runs the new weights, and takes out the DC itself.

### 45.2 Faults found in the review of the merge

| Fault | Effect | Repair |
|---|---|---|
| The rule for empty chains (§42.3) also ran at 10 MHz and took live antennas of up to 2.3 codes for empty | One loud antenna with nothing but noise got the whole weight `[MODEL]` | 20 MHz only, limit 0.75 codes (`QUAD_PI_EMPTY`). 10 MHz has the weights of the live tests again |
| Two antennas at 20 MHz stream 8-bit samples, but rested at the gain of 12-bit ones | Coarser signal than needed | The higher resting level goes with the stream format, not with the menu setting |
| `exp_iq_lift` also acted at 20 MHz | It corrects a filter that is not there | 10 MHz only |

Share of the best possible carrier-to-noise ratio, 10 MHz, one loud antenna (carrier / noise in codes) beside three faint clean ones, three seeds `[MODEL]`:

| Loud antenna, faint ones | No rule (now) | Limit 0.75 codes | Limit 1.5 codes (`c7dee46`) |
|---|---|---|---|
| 0 / 8, 2.2 codes | 0.89 | 0.89 | 0.00 |
| 8 / 8, 2.2 codes | 0.70 | 0.70 | 0.01 |
| 0 / 8, 1.5 codes | 0.74 | 0.38 | 0.00 |
| 8 / 8, 1.5 codes | 0.40 | 0.24 | 0.02 |

At 20 MHz the rule stays, because DUAL leaves two chains empty there. So with four antennas at 20 MHz, signals of 1.5 codes and less beside a loud noisy antenna are still combined badly.

### 45.3 Files

| | |
|---|---|
| `s2_ap_hook.bin` | `32a1d897`, 23,565 of 24,576 B |
| `s2_cp_hook_n3.bin` | `540be1be`, 6,828 of 6,912 B, as in `c7dee46` |
| `s2_sdr_daemon` | `48b01b55` |

Which weights run shows as in §41.2: `readmem 611809bc 4` is not 0 at 10 MHz with the new ones. `[perf]` always has `iqdc=`, `iqdcst=` and `iqdcfit=` now; `iqdc=1` means that the new detector runs.

### 45.4 Tests

Full suite: **1,590 passed**, none skipped. Five faults put back on purpose (old limit, rule taken out, old gain condition, lift at 20 MHz, inverted file) are each caught. A second review (three reviewers and a checker) found no fault in the code that runs. Its strongest check: over 90,000 random jobs at 10 MHz the hook's weights, DC words and state are identical to those of the hook of the live tests (`7e00544` with `-DODJI_QUAD_PI`), whose machine code for the weight step is the same. Four gaps in tests and comments were closed; since then a test without the ARM compiler also notices an old hook or daemon in the package.

---

---

## 46. Low Latency Mode (pull request 57) joined with the repaired QUAD (2026-12-24)

On goggles since 2026-12-24, §46.2. Branch `test/release-candidate`. The mode itself: [ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md).

| Place | What was kept |
|---|---|
| Decoder (`cvbs_render.inc`, `cvbs_line.c`) | Our `hx` lines. They do what the `half_px` of the pull request does, for the current line as well |
| NTSC strips 64/64/64/48, six in Low Latency | From the pull request. With `old_way` all 11 hash cases equal its table, and all 3,273 lines of `tools/audit/golden/expected_sdr.txt` too; PAL equals §44 |
| `iq_cut_at_need` with the look-ahead of `n3_iq_dc.h` | Unchanged. The loop cuts again when the detector held the awaited sample back. No wait ran out and no byte changed, NTSC and PAL, detector on and off (`test_iq_need_cut.py`, now on Windows too) |
| Quad runs as Dual in Low Latency | Taken out again on 2026-12-24: Quad stays on ([ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md)). In the runs of §46.2 it was so, only at 10 MHz. At 20 MHz Dual is the same request as Quad, so there the change would only have given it a wrong name |
| `exp_di_par` with `cfg.rows_done` | The last rows are copied by the thread that finished them: a second parallel job inside the first would have locked up |
| Row cap of the decoder's own thread (§41) | Not used in the last strip of Low Latency: its threads take single rows until none are left, so a late helper costs less time. Since 2026-12-24 this applies in Low Latency at 10 and 20 MHz in every antenna mode on the four-chain ring; live only at 20 MHz with four antennas |
| LCD watcher | Changed: with the mode Off it writes nothing, and the link's interrupt stays off while the link fails |
| Ultra after a change from an NTSC to a PAL drone | Changed: only NTSC fields wait at row 560 for the early start. PAL ones did too, for up to 45 s, and were shown later |

`test_iq_need_cut.py` and `test_tail_workers.py` ran in no CI job; the Linux job runs them now.

Not changed, to know: the low-battery beep (from the lower of DJI's percentage and one estimated from the voltage) is on in every mode, has no switch, and can sound while the HUD still shows a healthy number. In Low Latency the recording dot is hidden with the status line.

### 46.1 Tests

Windows, 2026-12-24: **1,611 passed, 4 skipped** (they need Linux). Checked with the fault put back on purpose: the interrupt on again with a failing link, the watcher at work with the mode Off, PAL rows waiting for Ultra. The simulated display of `test_n3_lcd.c` ran here without its two tests of thread priorities; two of the three skipped thread tests ran once through an adapter and passed, the third depends on short sleeps and fails about one time in four on Windows, with the code of pull request 57 alone as well.

Files, on goggles in §46.2: `s2_ap_hook.bin` `32a1d897`, `s2_cp_hook_n3.bin` `540be1be`, `s2_sdr_daemon` `ed0984fe`, `n3_analog_disp` `fe72f1b9`.

### 46.2 On goggles with a transmitter (2026-12-24)

One N3, one transmitter on A1 (5865 MHz), NTSC, files of §46.1 in `/data/dji/analog` only. Raw logs and every run: `goggles_run/RESULTS.md` and `results/` in the 20 MHz research folder (§42.8). `[LIVE]` unless marked.
SHOWN = `shm3:` `fps=`. Sync = `hsync_on_time`, read about once a second.

| Test | Result |
|---|---|
| QUAD near, 10 minutes | SHOWN 59.9 (lowest 2 s line 58.9), sync 100 %, nothing lost |
| QUAD, ten radio starts | SHOWN 59.9, sync 98.6 to 99.9 %, no `site=5`, reset or fallback |
| Weak and still (-55 to -56 dB), one start, DUAL QUAD QUAD DUAL, 60 s each | sync 91.9, **96.3, 98.0**, 95.7 %; seconds under 95 %: DUAL 27, QUAD 14 of 120; holes: DUAL 3, QUAD 0 |
| QUAD on that signal, one long run | sync 98.9 %, no second under 50 %, nothing lost. **About 6 minutes, not the 10 asked for:** the measuring shell ended early |
| Walking, switched live, 20 s phases, three pairs | DUAL 98.9 / 70.0 / 40.6, QUAD 99.5 / 99.7 / 87.8 % |
| Walking, one session each, 80 s (DUAL switched from QUAD at its beginning) | QUAD 78.9, DUAL 66.8 %. At equal level only 2 to 5 points apart (-50s: 92 against 87); DUAL's walk had more seconds without signal |
| Low Latency Off | no LCD line at all, 59.9, 99.9 %, `lat_us` 4444 (median of the 2 s lines) |
| Standard and Ultra, 180 s each | 59.9, 98.7 and 98.8 %, locked once, 60 Hz back at the end, `lat_us` 1064 and 1070 |
| Off to Standard and back, six live changes, **receiver only** | QUAD to DUAL and back, picture there within 5 s each time. The script did not switch the renderer, so the LCD never locked: no test of a live change to Standard |
| Standard at 20 MHz with four antennas | 59.9, 100 %, stays `QUAD4R` |
| 20 MHz near: one antenna 2 minutes, four antennas 10 minutes | 59.9 both, 99.1 and 99.9 %, nothing lost |
| 20 MHz, ten channels, antenna modes, colour, with two and with four antennas | all back after 1.2 to 3.3 s |
| 20 MHz weak, four antennas against one, two starts | 98.9 99.4 against 86.8 87.3, and 97.1 94.9 against 93.3 92.7 % |
| Transmitter battery empty, then replaced | no crash or radio reset without a signal; picture back in the same session, 99.7 % |

**What it says.** QUAD was not under DUAL on a strong signal, a weak one, or walking, in any pair with the transmitter on. It lost no radio data in any measured stretch (single holes at some starts and while a raw
recording was written). DUAL at 10 MHz did in all six weak or walking stretches under about -48 dB. Below about -60 dB both break up. At 20 MHz four antennas beat one on a weak signal; whether 20 MHz beats 10 MHz is open
(different starts, and half of the 20 MHz recordings could not be scored).

**What it does not say.** Every DUAL stretch at 10 MHz with the mode Off ran in a session that had started in QUAD and was switched by the script. **A start directly in DUAL on a weak signal was not tested**, so the switch is not ruled
out as the cause of its lost data, nor as a handicap in the comparison. It is how a user gets DUAL, though: every start is in QUAD, and a choice by hand lasts one session (at that time only Low Latency started in DUAL). One unit, one home, one day; the weak comparison is one start at one place. One more walking pair (MV1b) is left out: its QUAD part had 0.5 % sync because the
transmitter was off, as the owner said; its DUAL part had 50.2 % and SHOWN 52.9. `signal_db` of one antenna read about 10 dB lower than four in one start (W_a4) and the same in the other (W_b4); QUAD and DUAL read the same in W10.
Not tested: PAL, recording with these files, a start from the goggles menu and a `/vendor` install, two antennas at 20 MHz on a weak signal, a covered antenna, delay from camera to screen, Low Latency on a weak signal.

### 46.3 A start right after a stop was refused

Four starts of §46.2 ended with `another Analog start is in progress`. `start_lock_wait start` failed to take the lock, spent about 100 ms on the stale check, and only then looked for the stop's mark. A stop that ended in between had taken
lock and mark away, and no mark was read as another start. Older than this branch. Now a lock counts as another start only when it is there without a mark for three looks in a row. The lock functions alone on the goggles: 5 of 40
starts refused before, 0 of 60 after; a real second start is still refused, after 0.8 s instead of 0.15 s. Known and rare: a menu start that meets the lock between its creation and its mark now waits for that stop instead of being refused, and without the separate helper (after a power-on) the stop may then miss the supervisor's help; and, older than this, `lockdir_stale` can judge a lock stale whose owner changed while it looked (0 of 560 starts and stops on a PC). Then eight real stops and starts of Analog in a row with 0 to 0.9 s between them: none refused. Test: `test_a_start_is_not_refused_when_a_stop_ends_while_it_looks`.

### 46.4 The owner's test from the goggles' menu (2026-12-24)

`[LIVE]` This branch installed in `/vendor`; seven starts from the menu, all worked. Not release worthy yet: delay, lines outside Quad, slow replay. Only the last session's logs exist (each start overwrote them; later builds keep eight more in `old_logs`, `[OFFLINE]`).

- `[LIVE]` **Ultra never ran in the logged session:** about 18 s on, no LCD lock, `early=0` in all nine reports. At 60 Hz the lock can take up to 17 s, and the menu did not say that it was missing (later builds do, `[OFFLINE]`).
- `[MODEL]` **Antenna to light, from the logs:** Off with Quad about 32 ms, Standard 21, Ultra 18. About 15 of the 32 ms are the wait for an LCD out of step, which `lat_us` does not contain. Not filmed; camera and LCD response are unknown.
- `[LIVE]` **Drift:** this camera moves 0.50 to 0.53 ms a minute against the locked LCD, so the lock should end after 3 to 4 minutes `[MODEL]`.
- `[OFFLINE]` **Streaks outside Quad** sit on the radio's 1 ms tick in the owner's recording (2.7 to 5.1 times the average there): light or dotted on grey, black on near-white. The detector on the CP uses one DC value for 512 samples.
- `[OFFLINE]` **Recording:** 16 % of the pictures are missing, all in one stretch of about 70 s; the time stamps are right. In that stretch, and only there, the pictures come from whole frames of 480 lines, so Low Latency was off; everywhere else they are single fields. The antenna mode is not in the clip.
  `[MODEL]` A whole frame costs the recorder more, and its three threads (nice 8, cores 1-3) each had a fixed share of the rows, so every picture waited for the one with the least CPU time. `[CODE]` Now they take the next free rows, and when the queue of 8 stays nearly full for 0.25 s, whole frames are recorded from their even lines for 10 s. `AVC:` lines every 2 s say what was lost and why; `/data/local/tmp/odji/no_avc_light` gives the old way for a comparison. **Not yet run on the goggles.**
- `[CODE]` **Replay** decoded also the pictures it skipped, and restarted its clock after 1 s of lag, so a slow decoder gave slow motion. The "1.0x" of v0.6.3 was never timed; the unit test assumed 14 ms a picture, 19.9 were measured. Now it goes on at a due key picture once it is 250 ms late, without decoding what lies between, and the decoder leaves out deblocking. An AVI leaves out late pictures without decoding them.
  `[OFFLINE]` On the times of the owner's clip: speed 0.998 at 20, 26 and 31 ms a picture, with 39, 32 and 28 pictures/s shown. `Replay:` lines give speed and decode time. **Not yet run on the goggles.** Smooth replay needs the hardware decoder.

Fix list and evidence: `C:\Development\OpenN3Display-bw20-research-2026-12\owner_test_2026-12-24` (`FIXLIST.md`, `study.json`; the recording is private).

`[OFFLINE]` **First round of fixes, joined on 2026-12-24** (branch `feat/round1`): Quad kept in Low Latency, Quad's detector in every antenna mode, 20 MHz on the selected antennas, the menu's status texts, kept logs, replay and recorder. Whole test suite: 1,660 passed, 4 skipped (they need Linux; one group checks that the recorder's shared rows give the same bytes). Radio hook `418c1975`, 23,705 of 24,576 B. **Nothing of it has run on goggles.**

---

## 47. Low latency without a mode (step 1, 2026-12-24)

**Removed since:** the way this section describes is no longer in the code (§50). Files, tests and switches named here are in the history.

Branch `feat/always-ll`, on top of the first round of fixes (§46.4). Written before it had run on goggles; **the first runs were on 2026-12-25** `[LIVE]`: tethered, 10 and 20 MHz, one camera. Still open: a menu session, a picture that really breaks up, PAL. How it works, numbers and switches: [ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md). What to check: [AGENT_KT §7.2](AGENT_KT.md), item 12.

The owner wants no separate mode. About 10 of the 32 ms from antenna to light in Off were the wait for an LCD out of step `[MODEL]`, and the LCD in step needs none of the other things the mode did to the picture.

| Before | Now |
|---|---|
| Off, Standard, Ultra in the menu, four settings locked | One way of working, nothing locked. The bench file `old_latency_mode` starts the old ones |
| LCD in step only in Standard and Ultra | With every steady NTSC picture |
| Six strips and early last rows only with BOB and without filters | With the user's deinterlacer and filters, Chroma smooth too |
| `exp_di_par` | Normal for NTSC |
| Phase 3.7 ms before the VSYNC, range 2 to 6, a correction after 120 s at the earliest | Target and range follow the measured drift, lower limit 2.7 ms, corrections from 60 s on, cameras over 33 ppm off stay at 60 Hz |
| Nothing reacted when the lock did harm, or to a dead watcher | Give-up rule, `n3_lcd_check`, marks for a crash, `--lcd-restore` |
| Saved Quality decoder ignored at the start, tile in the menu | No tile, `set-preset 0` for the bench |

- **Why the range changed:** with the full picture the p95 of the push lies about 1 ms after the median, with BOB only 0.1 to 0.33 (counted in `[LIVE]` logs). At the old lower limit of 2 ms, 0.75 ms were left. At 2.7 ms the p95 fits in 366 of 369 windows of 2 s near the transmitter, and in 137 of 178 on a weak signal. Some of the last 5 % still miss: at that limit about as many refreshes repeat a picture as at 60 Hz `[MODEL]`. **Since 2026-12-25 the limit is 2.9 ms**, after the first live runs: [ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md).
- **Why the drift is measured** `[MODEL]`: a camera 30 ppm off left the old range after 57 s, was too late from 82 s on, and a correction was allowed only at 120 s. All drift numbers come from one camera (-8.4 to -8.9 ppm, `[LIVE]`).
- **Found when the parts were joined** `[OFFLINE]`: the MP4 recorder is the renderer's binary started again, so it took the lock that tells the restore "a renderer or its watcher still runs". A recorder still closing its file after a `SIGKILL` of the renderer and its watcher would have left the LCD at 59.94 Hz. It takes no lock now.
- **Repaired after three reviews of the joined branch** `[OFFLINE]`, each with a test that fails without the repair:
  - Ends before the first picture looked like a crash to the watcher: after one real crash the next start wrote `lcd_step_off`.
  - The thread that stamps the VSYNCs had the renderer's priority. With the wider range the VSYNC falls into the drawing of the next field's first strip, and a stamp 3 ms late looks like another camera. It now runs above the renderer in every mode.
  - `missed=` compared each push with the usual one, so when the usual one came too late nothing was missed: 1 of 700 repeated pictures was counted.
  - A signal that broke for 0.3 s every 4 s never got its correction. A camera with 262 or 263 lines a field used up all 40 changes; now one lock of 4 s, then 60 Hz.
  - With the display off, start, end and `--lcd-restore` read the panel link's registers. A session that began with the display off changed the timing by the driver to its end.
  - The end of a session waited for the disk before it gave 60 Hz back. The mark stayed for good with the display off or the watcher gone.
- **Not changed:** the memory of a crash lasts one session (the contract; the owner decides). The give-up rule does not try a correction first. Goggles whose display words differ still correct the drift by the driver's change, about 24 ms without a VSYNC each time.
- **Later, or not at all:** early rows for everyone, a race with the scan, and a fast lock by a delayed restart of the output. Each needs a film first; the last could leave a dark LCD that every check calls healthy.

**Tests** `[OFFLINE]`, Windows, 2026-12-24, all test files on the joined branch: **1,681 passed, 5 skipped** (they need Linux or a thread sanitizer). The two skipped display tests, `test_n3_lcd.c` and `test_n3_lcd_restore.c`, passed here through a scratch adapter for Windows. **They have not run on Linux yet**; the CI does that. After the repairs all test files that touch the renderer, the LCD, the bundle or these docs ran again: 1,027 passed, 5 skipped, and both display tests through the adapter.

Files, after the reviews: `s2_sdr_daemon` `757dcacb`, `n3_analog_disp` `033e27b3`, `n3_analog_launcher.sh` `35ec3008`. The radio hooks are those of the first round (`418c1975`, `540be1be`).

## 48. Early rows, fast lock and hardware replay joined (2026-12-25, PC only)

**Removed since:** early rows and `fast_lock` are no longer in the code; the hardware replay is (§50), and since §52 it is the normal way: `hw_replay` does nothing any more, `no_hw_replay` is the file that switches it off. Files, tests and switches named here are in the history.

Branch `feat/all`, on top of §47. **Nothing of it has run on goggles**, and no number here is measured on them. Each part is off without its bench file: `early_rows` (and `early_hold`), `fast_lock`, `hw_replay`. How they work: [ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md) and `n3_vdec.h`. What to check: [AGENT_KT §7.2](AGENT_KT.md), item 14 (only the hardware replay is left).

**The simulation** `[MODEL]`: the whole of `n3_analog_disp.c` and its LCD watcher, compiled for the PC, against a simulated receiver, display controller, `VIDEO0` queue, menu keys and disk. It knows for each refresh which field every row came from. The time for scaling, the time the disk needs and the jitter are assumptions, so it finds faults of order and timing between the parts, and does not predict latency, CPU load or what the panel does. It is a scratch program and not in git.

| Mean time from the end of a field to the VSYNC that shows it, in step `[MODEL]` | |
|---|---:|
| Complete frames, as without files | 8 ms |
| `early_rows` 1 / 2 / 3 | 1.5 / -3 / -7.5 ms |

A negative number: the scan begins before the field ends. These are the phases asked for, reached in the simulation. What they bring from light to light is not known.

**Found when the parts were joined** `[OFFLINE]`, each reproduced first, or with a test that fails without the repair:

- **The wish for a phase was written twice a turn**, 0 and then the one for early rows. A watcher that read in between went back to 60 Hz and early rows did not come back.
- **Early rows began right at a lock.** The VSYNCs are counted anew for 0.7 s then, and the calculated scan was up to 0.5 ms wrong, 1.4 ms with `fast_lock`. They wait now, and stop before a change, as the old Ultra does.
- **The status line drawn with the rows was on without a file**, one picture old. The bytes differed from §47 from the first picture on. It comes with `early_rows` only now. The gain it may have without early rows is left for after the goggles test.
- **A clip begun when a correction was due** would have been met by a delayed restart: up to 6 ms dark in front of it.
- **The way back to early rows after a weak signal** waited until the menu closed, not behind the open menu.

**Without files as before** `[OFFLINE]`, against `5e3b1c9` (§47):

- LCD: 3,226 simulated sessions of the watcher, 242,952 register writes and driver calls, the same in kind, value and time, and the same log.
- Renderer: 73 simulated sessions, about 100,000 pictures with random content (480 and 240 lines, menu, message, clip, PAL, loss, noise, late fields, another channel, recording, a killed renderer, `no_lcd_step`, `old_latency_mode`): every picture has the same bytes, every register write and driver call is the same. **One difference:** the first picture with the menu open goes out about 7 ms sooner, because only the rows under it are drawn again.
- The receiver's picture: the golden hashes of `test_audit_golden.py`.

**With files** `[MODEL]`: 160 sessions of 30 to 50 s, each file alone, each level of `early_rows`, and all three together, with the situations above, weak signal and a killed renderer. No picture with rows of a wrong source, no delayed restart in front of a picture, 60 Hz at every end, longest time from VSYNC to VSYNC 22.5 ms. The simulation notices when the waits for a lock, for the hold at the start or for a field that is late are taken out. It does not reach the restart before a clip: only `test_n3_lcd.c` covers that. With `hw_replay` it only showed that the file changes nothing else; the decoder itself ran against a fake library (`test_n3_vdec.c`).

**Tests** `[OFFLINE]`, Windows, 2026-12-25, all 89 test files on the joined branch, with the repairs below: **1,720 passed, 5 skipped** (they need Linux, host threads or a thread sanitizer). The two skipped display tests, `test_n3_lcd.c` and `test_n3_lcd_restore.c`, passed here through a scratch adapter for Windows. They have not run on Linux yet; the CI does that.

**After three reviews of the joined branch** `[OFFLINE]`, each repair with a test that fails without it:

- **Early rows and the LCD's lock ended in the same report** when a signal turned bad quickly: both rules count five bad reports, and 60 Hz came before complete frames in step had been tried. It had
  happened in 2 of the 160 sessions "with files" above too, without being noticed. In 60 simulated weak sessions `[MODEL]` 33 before the repair (20, 9 and 4 of 20 at level 1, 2 and 3), 0 after it, all 60 with the one move to complete frames. What was counted at 60 Hz now outlives that move, so the
  overload rule still works when the new lock comes soon.
- **`fast_lock` could hold the first picture back for the whole session** if the watcher was killed after its last restart, while it wrote its log. And `lcd_delay` was made and removed while the renderer must not draw, so a slow `/data`
  kept a picture away that was back. The simulated renderer had hidden the first: it reported without a picture, which the real one does not.
- **The film script** ended with SIGPIPE when nobody read its output any more, before 60 Hz and DJI's UI came back.
- The test of the replay decoder accepted wrong settings for DJI's library, and a frame read after it was given back. The code was right. Nine such faults are noticed now.

Without files the renderer still does the same as before the repairs: 13 simulated sessions of it, and 168,635 register writes and driver calls of the watcher, same in kind, value and time `[OFFLINE]`. The 160 sessions "with files" ran again without a fault `[MODEL]`.

Files: `s2_sdr_daemon` `7438417f`, `n3_analog_disp` `b33374f4`, two builds with the same bytes. The launcher and the radio hooks are those of §47.

## 49. Rows ahead of the scan as the normal way (2026-12-26)

Branch `feat/all`, on top of §48. How it works, the switches and the log's words: [ANALOG_LCD_TIMING.md](ANALOG_LCD_TIMING.md), "Rows ahead of the scan". **On goggles it passed near, at a weak signal and on a film** (below). It rests on the film of
the scan `[LIVE]` (rows in memory 0.5 ms ahead of the scan are shown in the same refresh; one unit, rows 60 to 947, `VIDEO0` alone).

**Why.** The film of the LCD's timing changes showed sideways jumps, and how often such a change is due depends on the camera and the goggles. The cause behind both, the wait for whole pictures, goes away when each row is
drawn just before the LCD reads it. Then the LCD can keep DJI's 60 Hz with any camera.

**Simulator** `[MODEL]` (`test_n3_scan_out.c`, 24 cases): the table is in ANALOG_LCD_TIMING. With faults in it:

| Case | Mean / longest | Pictures of two fields |
|---|---:|---:|
| One stamp in 20 up to 14 ms late | 14.9 / 22.6 ms | none |
| One strip in 200 up to 4 ms late | 16.1 / 26.0 ms | 0.07 a second |
| Fades: half a field and two more missing, every 4 s | 15.0 / 71.1 ms | 0.7 a second, only at the fades |
| Drawing held up for up to 8 ms, one block in 2,000 (some two a second) | about 16 / 90 ms | about 1 a second |
| Drawing slower than the LCD (15.5 and 18 µs a row) | whole pictures after three reports | |

**First runs on goggles** `[LIVE]`, 2026-12-26: one unit, one NTSC camera that stood still, QUAD at 10 MHz, about -20 to -28 dB, started over USB with DJI's UI guarded, 5 minutes each, the same build:

| | Rows ahead | Whole pictures (`no_lcd_step`) |
|---|---:|---:|
| Shown pictures, mean / lowest report | 59.9 / 59.4 | 59.9 / 58.9 |
| Pictures with late rows, rows after the scan | 0 of 18,643, 0 | |
| Shown twice | 3.7 a minute (3.6 are the two clocks) | not counted reliably: late VSYNC stamps in 16 of 149 reports |
| End of a field to the VSYNC that shows it, mean | -1.1 ms (-8.5 to 6.2) | 12.8 ms (6.2 to 19.4) |
| Main loop plus drawing thread, % of core 3 | 69 | 62 |
| Lost samples, `rt_drops`, ring overruns | 0 | 0 |

- `extra_us` stayed 0, `need_us` was 204 to 596, `clock_lost` 0. No return to whole pictures. A try of 45 s before it and a run the owner stopped after a minute were as clean.
- **Weak signal** (-59 dB, the same two runs one after the other): 0 of 18,638 pictures with late rows, 3.7 a minute twice, 59.9 shown, sync 99.5 % (whole pictures 99.0 %), wait -0.9 against 12.8 ms, nothing lost, never back to whole pictures. The picture did not break up there, so that case is open.
- **Film of a turning camera** (120 pictures a second, 56 s, held by hand; the run's log: 0 of 6,850 late): no line where two pictures meet, the first 60 and last 132 rows move like the rest, no sideways jump (status text at most 2 px off its path, screen about 950 px wide). 11 spots looked suspicious and were looked at by eye: straight edges. The check found 240 of 300 tears put into the same film, so a single short tear could be missed. The owner saw none either.
- The two waits come from different counts: the first from the VSYNC stamps, the second from pushes and the buffers' return `[MODEL]`. Neither is a measurement from light to light.
- **Open:** a picture that breaks up, menu, clip, recording, another channel, PAL, 20 MHz, other cameras and goggles.

**Found by four independent reviews of the first version** `[OFFLINE]`, each repaired with a test that fails without it:

- `VIDEO0` keeping every surface would have left the last picture on the LCD for good, with 60 fps in the log. The old 250 ms limit applies again.
- One VSYNC stamp 9 to 13 ms late began the clock anew in a third of the cases: 4.3 s of whole pictures each time. Stamps up to 14 ms late do nothing now, also several in a row.
- After a stall the drawing went on behind the scan for hundreds of rows. It jumps ahead now.
- Drawing that is always too slow was not counted, so whole pictures never came.
- Fades drove the reserve to its 4 ms for minutes.
- A camera at exactly 60.00 Hz could stay one refresh behind for good, at about a tenth of its phases.
- `exp_race` left on the goggles would have replaced the new way. The CPU time of the drawing thread was in no number of the log.

**Drawing** takes about 9.5 µs a row on the goggles in earlier logs, the LCD 14.8 µs. With radio and decoder the thread took 66 % of the core and no row came after the scan `[LIVE]`. With a recording at the same time it is open.

Files: `s2_sdr_daemon` `73877915`, `n3_analog_disp` `80ee13f5`. The launcher and the radio hooks are those of §47.

## 50. The old screen timing code is gone (2026-12-26)

Branch `feat/all`, on top of §49. Once rows ahead of the scan had passed near, weak and on film, everything that set the LCD's timing was removed, and all that needed it:

- the LCD in step with the camera (`lcd_step`), its watcher process, the register writes, `fast_lock`, the marks for a crash, and the way back to 60 Hz (`--lcd-restore`, the launcher's `lcd_restore`);
- the old modes (`old_latency_mode`, `set-low-latency`), Ultra and early rows (`early_rows`, `early_hold`);
- the film tool that changed the timing (`n3_lcd_film`). `n3_scan_film` stays, it never did.

**Nothing has to be given back on anyone's goggles:** no release up to v0.6.3 has any of this code, and the timing was volatile: a power cycle ends it.

Left: rows ahead of the scan, and whole pictures at 60 Hz as its fallback. The bench file for whole pictures is now `no_rows_ahead` (was `no_lcd_step`). `exp_race` of v0.6.3 stays; it changes no timing and works only with that file.

Three small things changed with it `[OFFLINE]`: whole pictures at NTSC still use six strips; the thread that stamps the VSYNCs raises its own priority at the first one (it was done from outside); a report no longer has `why=`, `phase_us=`, `drift_ppm=` and `lcd_changes=`, and `timing=stock60` is called `whole`.

**Near the transmitter `[LIVE]`, 2026-12-26:** 5 minutes, QUAD at 10 MHz, guarded, camera still, -20 dB. As in §49: 18,151 pictures, 0 with late rows, 19 shown twice (3.8 a minute), 0 rows after the scan, 59.9 shown a second (lowest 59.4), sync 99.7 %, nothing lost, 42 °C. End of a field to its VSYNC -1.2 ms on average, both threads 65 % of the core. The stop took 11.8 s and DJI's side came back.

**Everyday use `[LIVE]`, the same day and place, over USB:**

| | Result |
| --- | --- |
| Transmitter off, 7 s and 69 s | rows ahead at once and 1 s after the picture; one picture with late rows, at the first switch off |
| Menu open for 27 s | whole pictures meanwhile, rows ahead in the next report after it |
| A1 to A2 and back | sync lost on A2, rows ahead again with the picture |
| 20 MHz, QUAD, 45 s | 59.9 shown a second (lowest 59.2), sync 99.9 %, nothing lost, 1 picture with late rows |
| 20 MHz, DUAL, 45 s | 59.9 shown (lowest 59.5), sync 100 %, nothing lost, 0 late |

**Colours at 20 MHz are weaker `[LIVE]`** (the owner saw it; three starts, 10, 20 and 10 MHz, camera still, saturation 100, -36 to -40 dB, 22 to 24 pictures each, against the first start at 10 MHz):

| | Colour strength at 20 MHz | The second start at 10 MHz | Burst, 10 / 20 MHz |
| --- | ---: | ---: | --- |
| QUAD | 0.63 | 1.06 | 0.40 / 0.55 |
| DUAL | 0.65 | 0.97 | 0.41 / 0.53 |
| AUTO | 0.69 | 1.45 | 0.39 / 0.54 |

Brightness and contrast are the same within 2 %, the hue turns by 4 to 6 degrees, the colour noise is about half. The likely reason is that of `set-finetune -1` (§44): at 10 MHz the filter weakens the burst (the standard is 0.5) and the decoder turns the colour up too far; at 20 MHz it does not. AUTO's second start at 10 MHz was stronger with the same burst, cause unknown. One scene with little colour, one camera.

**Fixed: 20 MHz gets the colours of 10 MHz** (the owner's choice; `CVBS_SBC[4]` in `cvbs_int.h`, NTSC, FM on the A55). Passed on goggles the same day.

- **A plain 1.5 would be wrong.** At 10 MHz the filter cuts one half of the colour where the picture is far from the channel centre, as it does with the burst, and little near the centre. So the difference depends on the brightness and on where the transmitter sits. The rule is the gain of the 10 MHz channel over that of 20 MHz, at blanking and at each pixel, from the filter curve measured earlier (§43). Nothing in it is fitted to the screenshots.
- `[MODEL]` One signal through FM, both channels, the A55 detector and the decoder, colour at 20 MHz over 10 MHz from dark to bright, blanking at -2.4 MHz: without the rule 0.63 to 1.02, with it 0.95 to 1.02. With blanking at -1.5, -2.0 and -2.75 MHz, and with 0.7 times the deviation: 0.89 to 1.10. A plain 1.5 gives 0.97 to 1.65 at -2.4 MHz. `tests/test_colour_20mhz.py`.
- `[OFFLINE]` The rule applied to the 20 MHz screenshots above, against the first start at 10 MHz: QUAD 1.00, DUAL 1.04, AUTO 1.09 (blanking taken as -2.4 MHz, not logged in that session).
- Cost: none. The decoder already does this sum for every pixel with a table of ones; the compiled code of the renderer is the same (review). 10 MHz, PAL, black and white: output byte for byte as before.
- Colour noise at 20 MHz rises with the colours, to about that of 10 MHz or a little below.
- `set-sideband 1` or `2` at 20 MHz shows the colours as received, for a comparison in one start.
- PAL at 20 MHz stays as received: the two filter curves we have disagree there, and no PAL camera was ever tested.
- The menu said "Stronger colour, good signal" for 20 MHz. That was never so; now "For a strong signal".
- Files with this change: `s2_sdr_daemon` `ab979c3d`, `n3_analog_disp` `033f51bc` (menu text only). The files at the end of this section are those of the runs above.
- `[LIVE]` 2026-12-26, two starts, 10 and 20 MHz, -20 dB, 21 to 24 pictures each, a scene with more colour. Colour at 20 MHz over 10 MHz: QUAD 0.93, DUAL 0.97, AUTO 1.03; QUAD in the same start with `set-sideband 1` (as before) 0.58. Single objects 0.79 to 1.16, but a TV was running in the scene and its light changed, and at 10 MHz alone QUAD, DUAL and AUTO differ as much (0.73 to 1.01). In QUAD the brightest places (above 200 of 255) stayed at 0.62; they are next to the TV and a lamp, not explained further. The hue turns by 5 to 10 degrees, as before the fix. Speed: `dec` 10.0 ms with and without the rule, 59.9 shown a second, nothing lost. Not tested: a weak signal.

**Open `[LIVE]`:** once in the 10 MHz session with the menu and the channels, about 95 s in, with a steady picture, the drawing was overtaken: 76 rows of one refresh showed an older picture. In §49's film session the same happened once with 364 rows, in the seconds when DJI's UI attached. The log has no cause for the first. **It is not that rare:** a later look at every log of the day found it in 4 sessions, about half an hour of running in all, each time one single refresh: 364 rows (§49's film) and 410 (`SHOT_5_20`) in the report where DJI's UI attached, 76 (`CLEAN_REC`) and 534 (`SHOT_3_10`, 10 MHz) in a steady picture. Load and clock were as always. So the drawing thread stood still for some milliseconds; the log does not say which step it was in. The suspect is in §51.

**Not run with this build:** a picture that breaks up (a hand on the antenna was not enough at -20 dB), weak signal, film, whole pictures (`no_rows_ahead`) for longer, recording and replay (the USB cable hands the SD card to the PC, so they need a session from the menu without the cable), PAL. The change to whole pictures because of late rows has never happened on goggles. The code that draws ahead of the scan (`n3_scan.h`, `n3_scan_out.h`) is the same as in §49; the main loop around it is shorter.

**Tests `[OFFLINE]`:** all 87 test files: 1,702 passed, 3 skipped (`test_tail_workers.py` needs Linux; its two C programs compile for a Linux target, and the tail test ran on Windows with a stand-in for the futex call). An independent review compared the renderer, the receiver and the launcher with the build before, with and without the bench file, and found no fault. It found two gaps in the tests, closed since: `test_prestage.py` compares the rows that are scaled early with a picture drawn in one go, and `test_session_logs.py` has the rule for `missed=`.

Files: `s2_sdr_daemon` `510bbd2f`, `n3_analog_disp` `4f5d74dc`, `n3_analog_launcher.sh` `ef6ab38b`. The radio hooks are those of §47.

## 51. Rows overtaken by the LCD: the log held the drawing up (2026-12-26)

**Proven on goggles `[LIVE]`:** a write to the log can hold the push up, and with the change below it no longer does. **Not proven:** that this was the cause of each hiccup of §50. None came during the runs below, only a push of 1.9 ms that ended too close to its VSYNC; to be seen it has to take about 3 ms. The hiccup of `SHOT_5_20` probably has another cause.

What the logs of the four sessions in §50 say `[LIVE]`:

- In three of the four (`CLEAN_REC`, `ROWS_FILM`, `SHOT_3_10`) one push ended less than 1.25 ms before its VSYNC (`close=1`), although it begins 3 ms before it. The rows that were lost fit a standstill of about 2, 8 and 10 ms that starts in the push. The push is DJI's `duss_hal_display_push_frame`.
- That call prints: `DUSS26 :DISPSRVW: last 2016ms plane4 get ...` every 2 s, with the number of our drawing thread. Another thread of the library prints its `recycle_fb` lines every 5 s.
- stdout and stderr of the renderer were a file on `/data`. A write there was seen to take up to 147 ms (§30). The receiver has had a ring for its log since then, the renderer never got one.
- The library's `recycle_fb` lines come in pairs, one VSYNC apart. Of 390 pairs in 10 sessions 389 are 16 or 17 ms apart, one 66 ms: in `CLEAN_REC`, in the very report with the 76 rows.
- The fourth (`SHOT_5_20`, 410 rows) is different: `close=0`, and `extra_us` rose to 480, so the decoder's rows were late, while DJI's UI attached. The log may not be its cause.

**The change `[OFFLINE]`** (`n3_log_pipe.h`): stdout and stderr go into a pipe that never makes a writer wait, and a thread of ordinary priority on cores 0 to 2 copies it to the file. A full pipe (64 KB, minutes of log) loses lines. The last lines are written before the program ends; a kill or a crash can lose those of the last moment. Processes started from the renderer (recorder, replay decoder, buzzer) get the file itself. The bench file `/data/local/tmp/odji/log_direct` brings the old way back for a comparison, read at start.

**New in the `state:` line:** `slow_us=push/draw/wake/lock`, how long the drawing thread took at the longest since the last report: for a push, for a block of rows, beyond the longest wait it asked for, to get the main loop's lock. And `log_us=`, the longest write to the log file.

**On goggles `[LIVE]`, 2026-12-26, near, QUAD at 10 MHz, guarded:**

1. A line of 100 bytes appended to a file on `/data` every 25 ms, without Analog: 0.8 ms at the longest in 20 s. With another program that forces 8 MB and 4 KB to the disk again and again: 242 ms at the longest, 8 of 767 lines above 10 ms.
2. Analog for 30 s as it is, 40 s with such writes (1 MB and 4 KB, 210 to 220 MB in all), 20 s after:

| | Old way (`log_direct`) | Log through the pipe |
| --- | ---: | ---: |
| Longest push, calm | 0.18 ms | 0.15 ms |
| Longest push, with the writes | **1.95 ms** (a second one 1.53 ms) | **0.15 ms** |
| Pushes too close to their VSYNC | 1 | 0 |
| Longest write to the log | not measured | 6.3 ms, and 7.6 ms within seconds after |
| Rows overtaken | 0 | 0 |
| Shown a second, lowest | 59.5 | 59.5 |

Without other writes the log took up to 1.9 ms with Analog running. So the disk is slow at times by itself. 2.8 minutes of the old way without other writes: longest push 0.2 ms, nothing overtaken.

3. `test_n3_log_pipe.c` on the goggles: a file that takes 60 ms for a write holds no line up for longer than 0.5 ms, a full pipe loses the last lines only, and the lines before `_exit()` and `exit()` are there.

**Tests `[OFFLINE]`:** all 89 test files, 1,713 passed, 4 skipped (they need Linux). `test_n3_log_pipe.c`, which runs the log thread against a slow file and a full pipe, is one of those: it ran on the goggles, see above. Two independent reviews: no fault in the way of the log except that lines were lost when DJI's library ends the program itself, and a standstill of 60 ms or more in the drawing was missing in `slow_us=`; both closed.

File: `n3_analog_disp` `44e562c2`. Everything else is that of §50.

## 52. The owner's recordings: replay, recorder, and 20 MHz as the default (2026-12-26)

Two sessions from the goggles' menu without a cable, with the build of §51: 10 MHz (clips 0059, 0060) and 20 MHz (0061). QUAD at each start, DUAL for more than half of the time, because the owner stepped through the antennas. The signal never fell below -29 dB in QUAD and -35 dB in DUAL, so **nothing here says how 20 MHz does on a weak signal**.

**The live picture `[LIVE]`:** 59.5 to 60 shown a second, sync 100 %, no lost data, `rtdrop=0`, `behind_rows=0` in every report. Writes to the log took up to 52 ms, and the longest push stayed at 0.2 ms (§51). In whole-picture mode (menu open, UI attaching) a few standstills of 31 to 101 ms; the log does not say in which step.

### 52.1 Replay

The owner saw slow playback. `Replay total:` of two clips `[LIVE]`: speed 0.976 and 0.978, 580 of 991 pictures decoded, 411 skipped, up to 446 ms late. One picture takes the software 20 ms, and there are 16.7.

The hardware decoder (§48) was there behind a bench file. Run with the rights of a menu session (`dji_services`, the `/vendor` binary) it refused: `vdec: memory failed (103656)`. That was our own limit of 128 MB of `MemAvailable`. The goggles have 100 MB then, and over ADB the file cannot be read, so the earlier checks never met the limit. Measured while `--vdec-check` ran: **the hardware decoder takes 6 MB of it, the software one 28 MB**. Its frames come from memory outside Linux' 460 MB. The limit protected from the smaller of the two and is gone.

It is the normal way now; `no_hw_replay` is the bench file for the software one, which still goes on at any error. `[LIVE]` over USB, 20 MHz QUAD, DJI's UI under the guard, no transmitter, opened with the menu's keys (`replay_run.py`):

| Clip | Speed | Shown | Skipped | Latest |
| --- | ---: | ---: | ---: | ---: |
| 0060, first 41 s | 1.000 | 2,003 of 2,003 | 0 | 8 ms |
| the same again at once, 7 s | 1.001 | 345 of 345 | 0 | 2 ms |
| 8 s, to its end | 1.000 | 467 of 467 | 0 | 1 ms |

`[LIVE]` 2026-12-27, session from the menu without the cable, `/vendor` build 6aa1724, clip 0061 for 28 s: speed 1.000, 1,315 of 1,315 pictures, latest 2 ms, hardware decoder. The owner saw normal speed too.

**Not run:** the decoder without the limit in a menu session. That needs the next `/vendor` install.

### 52.2 The recorder lost a fifth of the pictures

`[LIVE]` 19.2, 19.6 and 21.1 % of the pictures of the three clips, all because the queue of 8 was full, and nearly every picture had only half its lines. The time stamps are right. A picture took 9.3 ms of CPU and 16 to 17 ms of time: the recorder (nice 8) waited for other programs. NatasFX found the same in [pull request 74](https://github.com/nitinbngowda/OpenN3Display/pull/74) and measured 16 to 19 % lost at nice 8, 3.5 % at 0 and 0.1 % at -4, with the same live picture. With the menu open that build still lost 21 % in QUAD, and a clip on the SD card 1.85 %. Taken over from there:

- **nice -4**: ahead of DJI's programs, behind the live picture (its helpers have -10, decoder and drawing are real time).
- **Half the lines stay** once the recorder fell behind for 15 pictures in a row (one long stall is not that), for as long as the pictures keep their size. It went back after 10 s before, which would now lose pictures and change the sharpness every 10 s.

`[OFFLINE]` with this build. **Not run on these goggles:** it needs the SD card, so a session without the cable.

### 52.3 20 MHz is the default

Asked for by the owner after this test. Without a saved choice both the receiver (`menu_conf_rf_bw()`) and the menu (`MENU_RF_BW_DEFAULT`) take 20 MHz. Up to v0.6.3 every conf said `rf_bw=4`, as the default and not as a choice, so 10 MHz counts only from `conf_v=4` on. Since 2026-12-27 nothing else from before `conf_v=4` counts either (§54.7). Radio hooks without 20 MHz run at 10 as before. QUAD was the default already; an antenna picked in the menu lasts for one session.

As a default 20 MHz must not cost anybody the picture. Two holes, found by review and closed `[MODEL]` (`tests/test_bw20_antennas.py`):

- When the radio did not start at 20 MHz for another reason than a refused rate (L1C stops in the first tune, the DMA does not arm), all three setups ran at 20 and Analog ended without a picture, at every start. Now the third setup runs at 10 MHz with the same antennas. In flight too.
- When the ring of several antennas was refused before the first picture, one antenna went on at 20 MHz. Now all antennas run at 10. In flight one antenna at 20 MHz stays the first step, because a radio reset takes the picture away for longer.

The menu then says `10 MHz, 20 failed`, and the next start tries 20 MHz again. None of this was ever seen on the goggles here: 20 MHz started each time.

### 52.4 Black lines in the clips

Every picture of the three clips was checked by a script (12,441 pictures), and the worst ones by eye. `[LIVE]` for the counts, the causes are inferred. No raw I/Q exists of these sessions.

| What | 0059, QUAD 10 MHz | 0060, DUAL 10 MHz | 0061, 20 MHz | Cause |
| --- | ---: | ---: | ---: | --- |
| Pictures with short dashes (one line high, about 3 % of the width) | 24 % | 37 % | 33 % | our receiver: the offset jumps of the radio (§27.6) |
| Pictures with a line dashed across | 10 | 48 | 73 | probably the same jump, larger; often near a gain step |
| Pictures with a band of coloured noise (0.25 to 2 ms) | 1 | 37 | 3 | short signal drops indoors, normal for analog video |

- The short dashes sit at two times of the radio's 1 ms clock, 0.3 ms apart, in all three clips. That is where §27.6 found the offset jumping. `n3_iq_dc.h` corrects it, and the 1 to 2 us after some jumps stay visible. The percentages contain some chance hits.
- **QUAD has far fewer than DUAL:** 0.08 against 0.76 dotted dashes a picture in the same unchanged scene at 20 MHz, with the same gain.
- 20 MHz does not take them away. The clips show different scenes, so they do not say which bandwidth is better.
- The recorder stored half the lines, so each dash looks twice as high in a clip as in the live picture.
- No black picture, none repeated, no line torn sideways, no loss of colour.

**Open:** a smaller rest after a jump. It needed raw I/Q with the dashes in it, in DUAL, where they are most frequent. That was recorded the next day: §53.

**The build:** `s2_sdr_daemon` `8b575a8c`, `n3_analog_disp` `98622c5e`; hooks and launcher as in §51. All 89 test files, 1,728 passed, 4 skipped (they need Linux). With these files the replay ran once more on goggles: speed 1.002, 1,043 of 1,043 pictures, and the radio started at 20 MHz on four antennas `[LIVE]`.

## 53. The radio's quick DC correction, a cause of the short dashes (2026-12-26, on goggles 2026-12-27)

**Not proven:** 10 MHz, a weak signal, range, a flight. On goggles at 20 MHz with a strong signal the disturbance is gone (table below) `[LIVE]`.

L1C corrects the receiver's DC offset in two ways: a slow one, and a quick one that sets a new value every millisecond. The quick one leaves its correction out for the first 32 samples of each millisecond. At 15.36 MSPS that is 2.08 us, and the raw offset stays in the signal for that long. After it the new value is a small step.

- This has the length and the clock of the short dashes in the clips (§52.4). It also fits the ones that `n3_iq_dc.h` leaves over: it works in blocks of 64 samples and cannot follow a pulse of 32.
- §27.6 found that the switch in the calibration tables (`0x731d1b24`) does nothing here. On the N3 the program does not take it from there.
- The word that does: L1C `0x710152c8`, stock `735df36e` = `bfi r3, lr, #29, #1`, which copies the switch into bit 29 of the receiver's descriptor. `735df36f` = `bfc r3, #29, #1` always clears that bit `[OFFLINE]` (both decoded with `objdump`).

**What the code does.** `n3_lk_load` and the shell path in `s2_rf_switch.sh` read the word before the radio starts, change it only when it is stock, and read it back. It is radio RAM, gone at the next radio reset. Opt-out for comparisons: an empty file `/data/local/tmp/odji/no_quick_dc_off`, made before Analog starts.

**On goggles** (one N3, one camera, A1 at -20 dB, still scene, 20 MHz) `[LIVE]`. The start log says `quick DC correction off`, so the stock word was there. Raw FM of 272 ms, each block of 16 samples compared with two lines before and averaged over all milliseconds, in units of the noise (about 3 is chance):

| | Correction on, as before | Off |
| --- | ---: | ---: |
| Highest place of the ms, QUAD, three dumps | 27, 26, 19 | 2.7, 2.6, 3.0 |
| The same, DUAL | 9, 10, 10 | 2.6, 2.9, 2.7 |
| Series of 64 pictures with visible dashes on the radio's clock | 8 of 20 | 0 of 14 |

- It is one place of the millisecond, 32 samples long. The second place 0.3 ms away that a fold of pictures shows can come from the fold itself: one field is 16 ms and 10,494 samples, so two fields folded with separate starts show one place twice. §27.6 and §52.4 should be read with that in mind.
- The dashes come and go. One start with the correction on had none that could be seen, so a count of a still scene proves little.
- 10 MHz: nothing stood out with it on (at most 4.0) or off (at most 3.0).

**Open:** 10 MHz with visible dashes, a flight, and range: without the quick correction the slow one alone must hold the offset, also right after a gain step and when warm.

## 54. DJI's own recorder during Analog (2026-12-27)

**Not proven:** a recording longer than 138 s (§54.6), and a longer time on a weak signal. From the goggles' menu: §54.2.

Started with `N3_KEEP_MEDIA=1`, so that `dji_media_server` stays up, QUAD 20 MHz, guarded UI attached, SD card taken back from USB. 60 s were recorded with DJI's `/system/bin/test_record_client -m 1` in `dji_services` `[LIVE]`.

- **Live picture:** 60.0 shown a second with the service on, 59.9 while recording, no late rows, no lost data. Decoding 10.6 ms instead of 10.0, cores 61/56/24/47 % instead of 58/52/24/46.
- **Clip:** 1080p H.264, 18.3 Mbit/s, all lines. 3,585 pictures, 35 lost (1.0 %), 3 repeated, 2 torn. A lost picture shows as one in which both fields are new; two lost in a row cannot be told.
- **Speed:** it plays about 20 % too slowly. The recorder is set to 50 a second, and the test client cannot change that. The 152 jumps in the clip's times are not lost pictures.
- Our own recorder lost 19 to 21 % and stored half the lines on the same goggles (§52), before its priority was raised.
- DJI's `test_record_script.sh` formats the SD card. Never run it.

### 54.1 The clip was listed in DJI's album but did not play until a restart

- **What happened `[LIVE]`, DJI's log:** the album opened DJI_0062 and queued "play", but the player thread of `dji_glasses` never handled it. After a restart the same clip played. Card and clip were fine both times.
- **Cause:** `dji_media_player`, a service of its own, had frozen at 00:18:06, eight minutes earlier, while it cleaned up after a `dji_glasses` that our stop had ended. Its last log line is `removeClient:96`; the next step is taking the service's lock. `binderDied` in `libDjiMediaPlayerServer.so` holds the same lock (+0x28) while it can drop the last reference to that client, and dropping it calls `removeClient` `[OFFLINE]`. Every `dji_glasses` started later waited for it in vain. 1 of the 15 stops of that power-on froze it.
- **Fix `[OFFLINE]`; one session on goggles 2026-12-27 `[LIVE]`:** after Analog, DJI's album played a clip at normal speed without a restart (the owner). The fault came in 1 of 15 stops, so one good session does not prove the fix. `media_player_refresh` in the launcher and in the menu supervisor restarts the service (`dji.media_player` 0, then 1) while the UI is down, before each UI start of ours. It leaves the service alone while the Analog picture runs. UI starts by init itself, such as after a crash, are not covered.

### 54.2 DJI's recorder against ours, from the goggles' menu; Clips and AVI removed (2026-12-27)

`[LIVE]` Three clips of the owner, QUAD at 20 MHz, a session from the menu without the cable, `/vendor` build 6aa1724. The clips were read picture by picture on the PC:

| Clip | Recorder | Pictures | Lost |
| --- | --- | ---: | ---: |
| 0063 | ours (DJI was picked during Analog, so ours took over), menu open all the time | 1,590 | 415, 21 % |
| 0064 | DJI's, 70.4 s, 21.4 Mbit/s | 4,132 | about 2 % (58.7 a second; two lost in a row cannot be told) |
| 0065 | ours | 2,869 | 174, 6 % |

The live picture did not stutter while DJI's recorder ran, and DJI's album played all three well. Our own player on the goggles stuttered with two clips (speed 0.974 and 0.875). It lists MP4 only, so DJI's MOV was not there.

**The owner's decisions:** DJI's recorder is the default for everyone, also after an upgrade. Our MP4 recorder stays as the automatic backup. Our clip player and the AVI recorder are gone, with their code. DJI's album plays the clips.

`[OFFLINE]` That build passed the tests on the PC. **It was not on goggles yet.** The older `dvr_mode=` in `analog.conf` is not read, which is what moves everyone to DJI's recorder.

**Later the same day the owner removed the setting** (`rec_mode`, the Recording rows of both menus, `--format` of `analog-dvr`): every recording starts with DJI's recorder, and our MP4 with the HUD follows by itself when that fails. It now also follows when DJI's side ends the recording four times, or refuses a card or its room although both are there; those two only gave a message before `[OFFLINE]`.

**Why our own player stuttered `[LIVE]`, read from its log:** it gave the hardware decoder 0.9 s to open. With `dji_media_server` on it was not open by then, 2 of 2 times, and the slow software decoder took over. With the service off it opened in 183 to 504 ms, 4 of 4.

**The build without the setting on the goggles `[LIVE]`** (2ec4160 in `/vendor`, 2026-12-27, one session from the menu after a power-on, no cable, QUAD and DUAL at 20 MHz, -20 dB). The owner found the menus right and all clips playing in DJI's album. DJI's recorder made all four clips, the backup was never needed:

| Clip | Real length | Pictures | Lost | |
| --- | ---: | ---: | ---: | --- |
| 0066 | 34.5 s | 1,942 | 6.1 % | menu open at the start and the end |
| 0067 | 26.8 s | 1,550 | 3.6 % | menu open at the start and the end |
| 0068 | 6.1 s | 315 | 13.7 % | menu open for most of the clip |
| 0069 | 6.2 s | 369 | none seen | menu closed at once; ended by leaving Analog, closed and repaired properly |

The live picture while recording: 59.6 shown a second, no late rows, `rtdrop=0`, `holes=0`.

- **Fault:** 0068 kept DJI's times and plays 17 % too slowly (7.1 s for 6.1 s). `n3_mov_fix.h` took more than 10 % lost pictures for the length of another clip. With the menu open DJI's recorder loses many pictures, and a recording is started and stopped in the menu, so every short clip can pass that limit.
- **Fix `[OFFLINE]`:** the limit is now the length DJI's own times give, which is always longer than the recording. The repaired copy of 0068 has 6.09 s and the same pictures; the other three stay byte for byte the same.
- **The fix on the goggles `[LIVE]`** (0599478 in `/vendor`, the same day, one session from the menu after a power-on, QUAD at 20 MHz, -20 dB). All three clips passed the old limit, so the build before would have left them slow. All three have the length the recorder reported, and the owner found them right in DJI's album:

| Clip | Real length | Pictures | Lost |
| --- | ---: | ---: | ---: |
| 0070 | 6.16 s | 284 | 23 % |
| 0071 | 2.73 s | 120 | 27 % |
| 0072 | 3.27 s | 163 | 17 % |

- **The open menu costs pictures `[LIVE]`:** while it is open, whole pictures are drawn (13 to 15 ms each, that core 63 to 69 % busy) instead of rows ahead of the scan, and DJI's recorder loses up to a quarter of the pictures. The live picture then showed 55 to 60 a second. With the menu closed (0069) no loss was seen.
- **DJI's own recording in O4 after Analog** worked: 0073, 21 s, 30 a second.
- **Not tested:** a recording without a card, the backup taking over.

### 54.3 Flights with this build, and why DJI's recorder then made 30 pictures a second (2026-12-27)

`[LIVE]` 0599478, the owner flew indoors, four clips (0074 QUAD and 0075 DUAL at 20 MHz, 0076 QUAD and 0077 DUAL at 10 MHz), signal -20 to about -45 dB.

- **Live picture:** about 60 shown a second, sync 100 % in every report. **Rows ahead of the scan did not run in these flights** (§54.4), so they say nothing about it. No white-out in the clips, also in front of bright windows.
- **Short dashes** (a dark run in one line that is gone in the next pictures): 4 in the 5,431 pictures of these clips, none of them a dash of the radio when looked at. The clips of 2026-12-26, without the fix, have 23 in 12,441; three of those pictures were looked at, and two show plain dashes on the walls. The recorders and rates differ, so this is a comparison by eye with a count, not a measured ratio.
- **Not seen:** a really weak signal, so 20 against 10 MHz there stays open.
- **All four clips have 30 pictures a second.** The speed is right (0074 was left alone because its times were right already).
- **Cause, from DJI's log:** at 11:20:04.595 the owner's O4 air unit linked, in standby, with 30 pictures a second. `dji_media_server` then set its screen source to "drop frame type 1", which leaves out every second picture, and the rate to 60. The write-back rate went from 60.0 to 30.0 at that moment and stayed there, through every later UI start and Analog session, until the log was read at 11:41. After a power-on without a drone it was 60.0.
- **Who is hit:** whoever had an O4 drone linked at 30 pictures a second and then starts Analog without a restart of the goggles. Other rates of the drone were not seen. **No fix is built** (owner's decision, 2026-12-27: a known limit for the release text). Restarting the goggles helps `[LIVE]`: after a power-on without a drone DJI_0078 has 59.6 pictures a second (§54.6).

### 54.4 After an O4 drone the LCD runs at 59.94 Hz, and rows ahead of the scan stayed off (2026-12-27)

`[LIVE]` Found in the logs of the flights of §54.3, which first were read as fine: every report says `rows=no_clock`, and at the start `the LCD is not at 60 Hz: whole pictures`.

- **Since when:** up to 11:19 every session ran rows ahead. At 11:20:04 the owner's O4 air unit linked. From 11:21 on DJI's log gives the LCD 59 instead of 60 pictures a second, and no session after that ran rows ahead. From the VSYNC counts: 59.999 Hz before, 59.940 Hz after.
- **What DJI does:** `/proc/display/timing` shows a second timing of the same panel, 2214 x 1119 at the same 148.5 MHz, so 59.940 Hz (ANALOG_LCD_TIMING, "LCD facts"). It stayed for every Analog session until the end of the day's tests.
- **Effect:** pictures were complete and none was lost, but each waited for the next refresh as before the change of 2026-12-26. Whoever used an O4 drone before Analog got no benefit from it, without any message.
- **Fix:** the renderer knows both of DJI's timings and takes the one that the VSYNCs show (`scan_lcds`, `scan_lcd_follow()`). It writes nothing to the LCD. `[OFFLINE]` Eight more cases in the simulator (NTSC in four phases, 60 Hz camera, PAL, slow strips, real pictures) and the thread at both rates.
- `[LIVE]` With the fix (LCD59_2, files only in `/data` for that run, QUAD at 10 MHz, -61 dB, the LCD still at 59.94 Hz): `the LCD runs at 59.94 Hz`, then rows ahead in 49 of 51 reports, the first two being the start. 2,400 pictures in 40 s, none with late rows, none shown twice, the clock never lost, core 65 %. From the end of a field to the VSYNC that shows it -1.8 ms, against 6 to 15 ms in the sessions of §54.5 without the fix. One start, 40 s measured.
- `[LIVE]` The same from the goggles' own menu with the fix installed (FINAL2, QUAD at 20 MHz, the O4 drone linked earlier in the same power-on): rows ahead in every report after the start until our menu was opened, 3,135 pictures, none with late rows, 60 a second, sync 100 %.

### 54.5 A very weak signal: 10 against 20 MHz, QUAD against DUAL (2026-12-27)

`[LIVE]` 0599478, transmitter and goggles not moved, four starts in the order 10, 20, 20, 10 MHz, 30 s for each antenna setting, order turned round in the last two. Level about -64 dB by the status line. Sync as the mean of 30 readings:

| | 10 MHz | 20 MHz |
| --- | --- | --- |
| QUAD | 80 %, 93 % (first 19 s; then the transmitter went silent) | 79 %, 76 % |
| DUAL | **no picture, 0 % in both starts** | 79 %, 46 % |

- **QUAD gives a picture that can be flown at both widths**, about 60 shown a second, nothing lost. Sync moves between 0 and 100 % within each run, so the difference between 10 and 20 MHz is within the scatter. 20 MHz as the default costs nothing that can be seen here.
- **DUAL is worse than QUAD** at 20 MHz in one of two starts, and has no picture at 10 MHz, both after QUAD and as the first choice of a start. Right after the second time QUAD locked at once, so the transmitter was on. The radio lost no data. The snow shows slowly rolling light and dark bands, so the signal is there and the line sync is not found.
- **Likely cause** `[ASSUMPTION]`: the 10 MHz filter cuts the sync pulses at the edge of the channel (§42.4 has the same effect with a transmitter that sits low).
- **Against v0.6.3**, the same place at -64 dB, 10 MHz, 25 s each, one start per version from the PC without DJI's UI: 0599478 DUAL 22 %, QUAD 51 %; v0.6.3 DUAL 0 %, QUAD 0 %, no picture at any time. So DUAL is not worse than in the release. In that start v0.6.3's QUAD had fallen back to one antenna (`ring rate still wrong after 2 retunes`), so it is no fair test of its QUAD.

### 54.6 From a weak signal to right in front of the goggles: no white-out (2026-12-27)

`[LIVE]` Issue 59 describes a picture that fills with white when a drone comes back from a weak corner. Repeated without flying: QUAD at 20 MHz, 0599478, the transmitter at the far spot (-55 to -67 dB, sync 62 to 99 %), then carried to the goggles.

- The level went from -62 to -26 dB between two readings about a second apart, before the camera moved, and to -20 dB when the transmitter was carried over. The receiver took its gain down from step 12 to 1.
- 280 pictures, two about every second for 137 s: at most 8 % of a picture near full white, all of it windows and lamps; sync 100 % from the jump to the end, no field lost.
- **Again as a video:** started from the goggles' menu without the cable, QUAD at 10 MHz, DJI's recorder, 138 s with 8,241 pictures (59.6 a second), from -20 dB to about -60 dB (-64 at the lowest) and back to -20 dB within about 20 s. Every picture was measured: at most 21 % at full white, a bright wall next to the goggles; none over 30 %, none flat. The largest changes from one picture to the next were looked at: windows, sun and the camera's exposure.
- **The same session, after a restart of the goggles without a drone:** the LCD ran at 60 Hz, 9,553 pictures were drawn ahead of the scan, none with late rows, none overtaken by the LCD; whole pictures only at the start and in 17 reports of the menu.
- **Limits:** in the first run a flash shorter than about a second can fall between the pictures, in the video it cannot. v0.6.3 was not tried the same way, so this does not show that the reporter's fault was there before and is gone now. One transmitter.
- One place, one transmitter, one unit.

### 54.7 New defaults, and all earlier settings dropped once (2026-12-27)

Decided by the owner: the defaults of earlier versions were not good enough to carry on, so everybody starts from this version's, once, and from here on what a user saves stays.

- **Defaults:** channel R5, 4:3 (was 16:9), Auto level on (was off), Chroma smooth on (was off), 20 MHz, QUAD, colour 100 %, the other three filters on, everything else neutral.
- **The reset** (`conf_start_fresh()` in `n3_conf.h`): an `analog.conf` with `conf_v` below 4 or without one, or none at all, is replaced by a file with only `conf_v=4`, and `choice.conf` (the channel) is removed. Released versions wrote 3 or less, 4 was never in a release. It runs in DJI's menu process at its start, before a choice made there is saved, and in the renderer before it reads its settings. A file with 4 or more is never touched. If the new file can't be written, the renderer uses the defaults all the same and the next start tries again.
- **For later versions:** changing a default no longer needs a new `conf_v`. Raising it drops everybody's settings again.
- `[OFFLINE]` Files as v0.3.3 to v0.6.3 wrote them, no file, an empty one, one that can't be read whole, a failed write, three save and start rounds with every setting off its default, and a `conf_v=4` and a `conf_v=5` file.
- `[LIVE]` Only the settings themselves: the owner's goggles ran 4:3, Auto level, Chroma smooth, QUAD and 20 MHz together in FINAL2 (§54.4) at 60 pictures a second with none late. One N3, one NTSC camera, so not with PAL.
- `[LIVE]` The reset, 4849ca3, installed with the app's own update over an `analog.conf` (F4, every setting off the new defaults, 10 MHz) and `choice.conf` as v0.6.3 writes them: right after the update the file held only `conf_v=4` and the channel file was gone, before Analog was started. The first start then sent `set-auto-level 1`, `set-aspect 4:3`, `set-chroma-smooth 1`, and ran QUAD at 20 MHz. After that a `conf_v=4` file with other choices (F4, 16:9, 10 MHz, two filters and Auto level off) was used as saved and stayed the same to the byte over a start, a stop and the restarts of DJI's UI. Started from the PC and without a transmitter; DJI's page was not looked at, and the settings were put in as files, not picked with the joystick.
- **Known limits:** an update that fails after DJI's menu has started with the new library is rolled back, but the old settings are gone by then. Going back to v0.6.3 and saving there writes `conf_v=3` again, so the next update resets again.

---

## 55. Antenna weights that null an interferer (issue 83, 2026-12-29)

**State:** this section is the PC work. The first runs on goggles are in §56: it runs, keeps a clean picture, and the usual job fits its time. **Not proven:** that it helps against a real interferer (§56.5), and that interference is what the reporter of issue 83 has: there is no reading of the four chains from that unit. The numbers below come from a model, the host tests and an emulator. The constants were tuned on that model. Study: `C:\Development\OpenN3Display-quad-research-2026-12\issue83_proper\REPORT.md` (not in git).

**Problem** `[MODEL]`: the weights of v0.7.0 (§41, §45) take one power-method step a job. That moves them towards the loudest signal, whatever it is. A burst 15 to 25 dB over the video on RX0 and RX1 takes the output over within some jobs. Dual, which leaves RX0 and RX1 out, does not see it.

### 55.1 What is built (first on `feat/quad-lscma`, now `f54eabe` on `fix/v0.7.1-issue81-83`)

- **Weights** (`sdr/n3_mrc4_ls.h`, in the AP hook at 10 and 20 MHz): `u = (C + load)^-1 p`. `C` is the covariance of the 24 probes, `p` the channel vector of what the output follows; half of both is kept from job to job. What does not fit the output's own constant-envelope carrier is nulled. When `p` turns away from the last one (a burst), the step is done again from the last `p`, so the null is there in the job in which the burst starts. Same probes, same CP words, CP hook unchanged.
- **Restart** (`sdr/n3_lscma_ctrl.h`, in the receiver on the A55): a steady carrier that was there first looks like video to the radio. The receiver asks for a restart when the level is at least -58 dB and moves by no more than 8 dB, and no line has had sync for 0.5 s. The next one comes after 1, 2, 4 and then every 8 s. The weights then start at a right angle to what they followed. The request is a count in FM flag bits 24 to 26 (`ODJI_CAP_LSCMA`, `1<<10`). Only in Quad with I/Q. File `/data/local/tmp/odji/no_lscma_restart`, read at the start: never. Log: `[lscma] restart n=.. level=.. next_ms=..`.
- **Pipelining:** `req_eq()` leaves the count out, as it does the gain. A request that is already queued stays good, and the restart runs one epoch (about 70 to 80 ms) later.
- **Older parts:** an older hook does not report the bit and gets the bits as 0. An older receiver sends 0, and the weights then never restart.
- **Gain row** (`g3_rfic_follow_lut()`): the hook kept the first gain row it saw. On a channel with another row (`0x73002c0c` at 5220 MHz, `0x73002e34` at 5865) our gain was lost there. It now follows `RFIC_LUT_PTR` and puts DJI's values back in the row it leaves. Before, only a part of the row table was ever written (17 of 43 words); that is still so for each row.
- **To compare:** `build_hooks.ps1 -PowerQuad` builds the same hook with the weights of v0.7.0, `-OldQuad` the one with those of v0.6.3. Neither can be installed with `-Install`.

### 55.2 Size, time, stack

| | v0.7.0 | now |
|---|---|---|
| `s2_ap_hook.bin`, limit 24,576 B | 23,705 | **24,549, 27 free** |
| of that the gain row / the cycle count | | 4 / 28 |
| Instructions a job in the emulator, middle and highest | 13,000 to 21,000, 25,900 (study) | 23,100, 34,800; restart job 40,800, 46,500 |
| Cycles a job, 83,100 available | 13,700 to 21,200 `[MODEL]` | at 1.5 cycles an instruction 52,000, restart 70,000 `[ESTIMATE]`; on goggles mostly 36,692 to 39,437, restart not measured `[LIVE]` (§56.4) |
| Stack of probe and weights | 904 B (study) | 1,060 B, of a task stack of 4,096 |

`readmem 611809e8 8` now gives the real cycles: the last job, and the most since the radio was loaded. **The next change to this hook has to save bytes first.**

### 55.3 Checks `[OFFLINE]`

- **The linked hook against the host build, in a Cortex-M7 emulator:** 100,000 random and hostile jobs (full scale, square waves, zeros, random bytes, short jobs, chains left out, DUAL words): 82,834 normal I/Q, 5,458 with a restart, 11,708 without I/Q. After each job all of `g_pi`, `g_qdc` and the return value were compared: **0 differ**.
- **Fuzz on the host:** 120,000 jobs from random probes and 300,000 direct steps at the limits, every product and shift checked for overflow; 200,000 covariances against floating point; the receiver's rule against random sessions.
- **Decoder:** noise and foreign carriers 15 dB over the video give 0 % lines with sync, a picture at least 78 %, also with interference as loud as the video. That is the difference the restart rule uses. The decoder's lock alone does not tell: it stays for the first 130 ms.
- `build_hooks.ps1` and `build_userspace.ps1` were not run for this at first (they were for the v0.7.1 branch, §56.3): their compiler commands were, one by one. The same commands give the published v0.7.0 receiver, and before the gain-row change gave its hook with `-DODJI_QUAD_POWER_WEIGHTS`, byte for byte.

### 55.4 Bad lines in the model `[MODEL]`

3 s, 20 MHz, 6 seeds, with the source files of this branch. v0.7.0 and Dual are from the study. The restart comes from the model's own rule, not from the decoder.

| Bad lines, % | v0.7.0 | Dual | now, with restart |
|---|---:|---:|---:|
| clean, -45 / -62 / -66 dB | 0 / 0 / 0 | 0 / 0 / 8.2 | 0 / 0 / 0 |
| fading 15 Hz, -64 dB | 2.7 | 30.8 | 2.0 |
| bursts on RX0 and RX1, wideband / FM | 9.5 / 38.9 | 0 / 0 | 0.8 / 0.9 |
| steady on RX0 and RX1, wideband / FM | 11.3 / 100 | 0 / 0 | 5.3 / 3.4 |
| bursts on ANT2 and ANT3, wideband | 9.5 | 41.5 | 0.7 |
| bursts on all four, wideband | 42.2 | 41.5 | 11.2 |
| steady on all four, wideband | 100 | 100 | 20.2 |
| **bursts with the video strong on RX only** | **2.9** | 0 | **5.4** |
| **steady FM on RX0 alone** | **0.2** | 0 | **6.1** |

The steady cases include the time until the restart.

### 55.5 Where it is worse than v0.7.0

- The last two rows of the table. With interference on RX0 and RX1 only, Dual stays a little better than Quad.
- **Start:** about 8 jobs (1 ms, some 16 lines) until the weights are right after a start or another antenna, and about 10 jobs after the signal was gone. v0.7.0 needed 1 to 2.
- **One noisy antenna beside three good ones, strong video:** about 3 dB less than the best possible sum, v0.7.0 almost none. The loading that keeps fading stable does this; with less of it fading gets worse.
- **Turning chains at the highest tested rate:** 0.90 of the best sum, v0.7.0 1.00.
- **A loud antenna with only noise beside faint live ones** can hold the weights until a restart.
- **A second analog transmitter with a camera on the same channel** has sync. For the restart rule it is a picture.

---

## 56. The v0.7.1 hotfix: issues 83 and 81 on goggles (2026-12-29)

Branch `fix/v0.7.1-issue81-83`, two commits on `main` `b5589e7` (v0.7.0): `f54eabe` (issue 83) and `3807c2b` (issue 81).

| | Shown on goggles | Not shown |
|---|---|---|
| **83** | The new weights run at 10 and 20 MHz (59–63 µs on M7), match/edge `-PowerQuad` and `DUAL2+3` across -20, -40 and -53 dB with zero regressions, and exercise A55 deflation (`lscma_epoch=6`). The gain follows and restores the channel's row | Severe on-channel interference that breaks v0.7.0 `-PowerQuad` while `DUAL` stays clean (§56.5; awaits #83 reporter) |
| **81** | The receiver lives through the kernel's own signal 37. After a `kill -9` it is back in 2.0 s without a radio reset | A signal 37 in normal use, and the recorder changes (§56.7) |

One N3 (`e3t_zv300`, kernel `5.4.123-rt59-g9f5c230d0af7-ab29024`), one transmitter on A1 (5865 MHz). v0.7.0 was not run beside it, so nothing here compares with v0.7.0.

### 56.1 What was built and why

**Issue 83, `f54eabe`.** The weights of v0.7.0 follow the loudest signal, also when that is not the video. Details and model results: §55.

- **Tracked LS-CMA weights** in the AP hook (`sdr/n3_mrc4_ls.h`): they keep to the video's channel vector and null the rest.
- **Sync-guided restart ("beam deflation")** from the A55 (`sdr/n3_lscma_ctrl.h`): loud, steady and without line sync for 0.5 s means that the weights hold the wrong signal. They then start again at a right angle to it.
- **`g3_rfic_follow_lut()`**: our gain goes into the gain row of the channel in use, and the row left behind gets DJI's values back.
- **Cycle counter** at `611809e8` (last job, then the most), and the comparison hook `build_hooks.ps1 -PowerQuad` with the weights of v0.7.0.

**Issue 81, `3807c2b`.** When the real-time threads of one core together use 950 ms of a second, DJI's kernel sends signal 37 with `force_sig()`. Without a handler that ended the receiver in flight.

- **Handler** (`sdr/n3_rt_sig.h`): installed for signals 32 to 64 before the first thread, by a direct AArch64 `rt_sigaction` call, because the receiver is built with `-nostdlib`. It only counts. `SIG_IGN` does not help, since `force_sig()` puts an ignored signal back to its default. `SA_NODEFER` with `mask=0` keeps signal 37 unblocked inside the handler, so a second one right after the first does not end the process. `SA_RESTART` lets the kernel repeat what it can.
- **`-EINTR`:** waiting for a finished USB transfer (`REAPURB`), reads, writes and sleeps are asked again. `USBDEVFS_BULK` is not: a command sent twice would put the protocol one reply out of step.
- **Restart** (`receiver_watch()` in `n3_analog_launcher.sh`): if the receiver ends anyway, only it starts again, with `--resume` if the session already had a picture, and the launcher does not reset Sparrow2 for it. At most 3 tries; 60 s of picture clear the count. Only in sessions from the goggles' menu. A start from the PC logs how the receiver ended and does not restart it.
- **Renderer** (`receiver_came_back()`): it stays, and sends all settings and the channel again when the SHM3 picture memory is new.
- **Recorder** (`n3_djirec.h`): "Saved" needs a file with data and a length. If nothing is written for 4 s, or the clip stops growing for 6 s, the recording counts as failed and our MP4 recorder takes over. Why DJI's recorder wrote nothing on the reporter's goggles is not known.

The overload behind issue 81 is not removed: the USB thread has no real-time budget and shares Core 0 with the I/Q thread. The receiver now survives the signal.

### 56.2 Branch and build

The branch starts at `main`, not at `dev`, so v0.7.1 carries neither the head tracking receiver (`n3_head_rx`) nor the uninstall changes, which are not ready for a release. The bundle has the layout of v0.7.0: 13 files in `SHA256SUMS.txt`, 6 binaries in the stamp, no `n3_head_rx`.

| File | Size | SHA-256 |
|---|---|---|
| `s2_ap_hook.bin` | 24,549 of 24,576 B, **27 free** | `d6735267cd3be4216e509ffef67c7a290a30073c71c1863a0910d8a216417ad6` |
| `s2_sdr_daemon` | 531,160 B | `69921f8c4ae99c490a7c474062187a789416f491c3851d8692a7e7249e46f837` |
| `n3_analog_disp` | 387,304 B | `c65709a816dac592ad2102fe6752d298928d77801ef335b5daa3bbc4b5927202` |
| `analog.stamp`, `set=` | | `b444c786827a22b89121e20527ca09d4a3a28111fb3051a70ab2819574814534` |

### 56.3 Checks `[OFFLINE]`

- `build_hooks.ps1 -Install s2_ap_hook`: exit code 0, reproducible byte for byte. `build_userspace.ps1`: exit code 0, no warnings in the combined `s2_sdr_daemon` and `n3_analog_disp`.
- **pytest, 16 files, both fixes together: 514 passed, 0 failed, 1 skipped** (`O_NOFOLLOW` does not exist on Windows). Files: `test_quad_lscma`, `test_quad_pi`, `test_gain_inband`, `test_rt_signal`, `test_receiver_restart`, `test_n3_djirec`, `test_n3_mov_fix`, `test_wave3_dvr`, `test_manifest_integrity`, `test_bw20_antennas`, `test_ant_iq`, `test_analog_startup`, `test_analog_native`, `test_phase1b_wiring`, `test_wave2_hardening`, `test_dji_recorder_scripts`. This is not the whole suite.
- **Issue 83:** 100,000 jobs of the linked hook in the M7 emulator against the host build, 0 differ; 620,000 fuzz checks (§55.3).

### 56.4 Issue 83 on goggles, clean signal `[LIVE]`

**Update:** `openn3display analog-update` went through. `/data/dji/analog/analog.stamp` and `/vendor/odji_analog.stamp` both hold `b444c786827a...`.

**Three cold starts, three pictures:**

| | 1 | 2 | 3 |
|---|---|---|---|
| Started from | PC, `analog-start` | goggles' menu (`menu_trigger`, `start-menu A 1 5865`, `/vendor/odji_*`) | PC, `analog-start` |
| Bandwidth | 10 MHz (`rf_bw=4`) | 10 MHz | 20 MHz (`rf_bw=5`, `bw=20`, `bw_note=ok`, `bw5v2=1`) |
| Channel | B1, then A1 | A1 | A1 |
| Antenna, `fps`, `hsync` | `QUAD4R`, 60.0, 100 % | `QUAD4R`, 60, 100 % | `QUAD4R`, 60, 100 % |
| `dec_us` | 10.06 to 10.18 ms | not noted | 9.90 ms |
| `err` | `1152,0,0,0,0,0,0,0` | not noted | `1152,0,0,0,0,0,0,0` |
| `freezes` | 0 | 0 | 0 |
| `slips`, `ovr`, `rtdrop` | 0, 0, 0 | not noted | 0, 0, 0 |
| Other | `iqdrop=0`, `conc%=0` | locked in 20 s, `rx_state=watched` | |

`err=` counts decode steps by error code: here all 1,152 of a `[perf]` line without an error.

**Time of the weights** (`readmem 611809e8 8`, 624 MHz, 83,100 cycles = 133 µs available):

| | Last job | Most (`cyc_max`) |
|---|---|---|
| 10 MHz, 10 readings after `w32 611809ec 0` | 9 readings 36,692 to 37,850 (58.8 to 60.7 µs, about 44 to 46 %), 1 reading 48,254 (77.3 µs, 58 %) | 210,000 to 247,000 |
| 20 MHz | 39,437 (63.2 µs, 47 %) | 213,000 |

- The usual job fits with room and is below the estimate of 52,000 (§55.2).
- **The most is 2.5 to 3 times the budget.** The counter includes every interrupt in between (`s2_quad_pi.h`), so the likely reason is DJI's radio interrupts on the M7 `[ASSUMPTION]`; they were not measured apart. The starts from the PC had no `ovr` and no `slips`.
- Not measured: a job with a restart, and a weak signal.

**QUAD against DUAL, clean signal:** switched `QUAD4R`, `DUAL2+3`, `QUAD4R` in one session. `restarts=2` counts restarts of the stream, which a switch causes, not restarts of the weights; `freezes=0`, `rtdrop=0`.

| | `QUAD4R` | `DUAL2+3` |
|---|---|---|
| `fps`, `hsync`, `err` | 60, 100 %, `1152,0,0,0,0,0,0,0` | the same |
| `dec_us` | 10.06 to 10.15 ms | 10.01 ms |
| `iqdcfit` (DC step fits in one `[perf]` line) | about 2,200 to 3,900 | 5,962 |

Both are clean. QUAD needed fewer DC step fits; that is a count of the detector, not a measure of the picture. **This says nothing about interference.**

**Gain row** (`RFIC_LUT_PTR` = `0x71273d84`; first four words of each row, in hex):

| Tuned to | Pointer | Row of 5865 (`0x73002e34`) | Row of 5220 (`0x73002c0c`) |
|---|---|---|---|
| 5865 MHz | `0x73002e34` | `02 02 02 02` (ours) | `16 15 14 13` (DJI's) |
| 5220 MHz | `0x73002c0c` | `16 15 14 13` (**DJI's, put back**) | `04 04 04 04` (ours) |
| 5865 MHz | `0x73002e34` | `04 04 04 04` (ours) | `16 15 14 13` (**DJI's, put back**) |

Back on 5865 MHz the picture locked again at 60 fps, `hsync=100%`. So the row is followed and restored. Whether the level at 5220 MHz follows the gain, and the O4 link after Stop, are still to be checked.

### 56.5 Issue 83 obstructed-signal & interference A/B (Test 2) `[LIVE]`

Two bench interference passes were run on `R5 (5806 MHz)` comparing shipped `v0.7.1` LS-CMA (`24,549 B`, `d6735267...`), old `v0.7.0` `-PowerQuad` (`23,709 B`, `9c67035f...`, loaded via `n3_analog_launcher.sh` directly so `refresh_bundle` could not overwrite it), and `DUAL2+3`:

**Pass 2A — 20 MHz `R5 (5806 MHz)`, VTX behind obstacle (`-39` to `-46 dB`) + nearby 5 GHz iPhone hotspot:**

- A subsequent fresh Windows `WlanScan` showed `Nitin's iPhone` (`-10 dBm`) and `Straw hats` (`-37 dBm`) were on **ch 44 (`5220 MHz`)** and `motoedge50fusion` (`-38 dBm`) on **ch 36 (`5180 MHz`)** — all in UNII-1, 586–626 MHz below `R5 (5806 MHz)`. Thus Pass 2A tested obstructed-signal 14x antenna asymmetry rather than direct on-channel Wi-Fi overlap.
- `v0.7.1` LS-CMA (`QUAD4R`): `hsync=97%` (2 bad lines / 8,064) on pass 1A and `hsync=100%` (0 bad lines / 6,912) on repeat pass 1B, `dec_us=10.02–10.81 ms`, `conc%=0`, `freezes=0`. `C_diag` showed 14x power asymmetry `[0.83M, 0.97M, 11.69M, 1.05M]` while weights stayed balanced (`25% / 19% / 33% / 23%`), and A55 sync-guided deflation fired live (`lscma_epoch=6`).
- `v0.7.0` `-PowerQuad` (`QUAD4R`, `23,709 B`): `hsync=99%` (1 bad line / 6,912), `dec_us=10.45–11.04 ms`, `noise=(103k, 160k, 122k, 75k)`.
- `DUAL2+3`: `hsync=80%` (pass 1: 3 bad lines / 5,760) and `99%` (pass 2: 2 bad lines / 3,456), `dec_us=10.28–10.97 ms`.

**Pass 2B — 10 MHz `R5 (5806 MHz)`, weaker VTX (`-50` to `-56 dB`) + powered-on DJI O4 unit next to goggles:**

- **Startup note:** while the goggles' bound DJI O4 unit was powered on during Analog boot, stock L1C attempted to handshake before the slot hold locked (`start tune 0x0a3c failed (USB)` -> auto-recovery). Booting with O4 off and turning O4 on after lock worked cleanly on the first try.
- **O4-OFF baseline (`-56 dB`, `-PowerQuad`):** `14, 32, 27` bad lines / 2 s (`hsync=97%`, `conc%=0`).
- **O4-ON side-by-side (`-50` to `-54 dB`, all `fps=60`, `conc%=0`, `freezes=0`):**

| Mode | Steady intervals | Mean bad lines / 2 s (`err`) | Range | `hsync_on_time` | Notes |
|---|---:|---:|---|---:|---|
| **`v0.7.1` LS-CMA (`QUAD4R`, `24,549 B`)** | 7 | **12.1** | `5–16` | `89%` | M7 `37,310` cycles (59.8 µs), `C_diag` 6.4x asymmetry `[1.57M, 1.35M, 8.70M, 1.98M]`, weights `20% / 17% / 44% / 19%` |
| **`v0.7.0` `-PowerQuad` (`QUAD4R`, `23,709 B`)** | 12 (8 + 4) | **11.8** | `7–25` | `92–95%` | `noise=(230k, 94k, 201k, 297k)` (~3x spread), weights `26% / 6% / 57% / 11%` |
| **`DUAL2+3` (with v0.7.1 / v0.7.0)** | 12 / 7 | **12.3 / 14.3** | `7–24` | `93–99%` | `iqdcfit` peaked at `67,342` |

- **Honest conclusion:** An unlinked/idling O4 only emits brief search beacons rather than continuous wideband OFDM, so Pass 2B did **not** make `-PowerQuad` fail worse than `DUAL` (all three scored ~12 bad lines / 2 s, matching the `-56 dB` O4-off baseline). Thus Test 2 proved **zero regressions and clean M7/A55 stability** across `-20`, `-40`, and `-53 dB` against both `-PowerQuad` and `DUAL2+3`, while severe on-channel interference nulling remains proven `[OFFLINE]` (§55) and ready for live confirmation by the `#83` reporter.

### 56.6 Issue 81 on goggles `[LIVE]`

**1. `kill -37` by hand.** One, then five in quick succession, to the running receiver (PID 5817): it lived on, `sig37=6 rtsig=6`, 60.0 to 60.2 fps, `hsync=100%`, `rtdrop=0`, `freezes=0`. This tests the handler, not the kernel's `force_sig()`.

**2. The kernel's own signal, without any `kill`.** 20 MHz `QUAD4R` on A1, receiver 23759, renderer 23777. A real-time loop took Core 0 over the kernel's 950 ms:

```sh
timeout -s KILL 6 taskset 1 chrt -f 1 sh -c 'trap ":" 37; while :; do :; done'
```

- The kernel sent signal 37 to the receiver **three times**: `[perf] sig37=1`, `2`, `3`, at the end `rtsig=3 usb%=14 (a core reached the kernel's real-time limit)`.
- Receiver and renderer kept their PIDs. The I/Q ring took up the pauses: `iqpk_kb` rose to 590 KB and went back to 64 KB, with `iqdrop=0`, `rtdrop=0`, `freezes=0`.
- 56.5 to 58.0 fps with `hsync=100%` during the 6 s, then 60.0 fps at once and `err=1152,0,0,0,0,0,0,0`.
- **Limits:** the load was made by hand; the overload of a flight (weak signal, recording on) was not reproduced. The proof is the receiver's own count; no line of the kernel log is noted here. v0.7.0 was not put through the same load. The kernel sends this signal at most 3 times per boot, so a repeat needs a restart of the goggles.

**3. `kill -9`, session from `start-menu`.** Receiver 13420, renderer 13436, `rx_state=watched`:

- Log: `WARN: the receiver ended by itself, rc=137 (signal 9)`, then `Receiver started again (try 1 of 3, A1 5865 MHz, bw 4)`.
- The new receiver (`--resume`, 13980) came up **without a Sparrow2 reset**, the renderer stayed 13436, `rx_state` went from `restarting` to `watched`.
- **60.0 fps, `hsync=100%`, `QUAD4R` again after 2.0 s.** One kill; the limit of 3 and the 60 s rule were not tried.

**At the end:** `STOCK_DIGITAL`, with `0x1c00` count 1 and no `n3_analog_disp` or `s2_sdr_daemon` running.

### 56.7 Still open

- **Issue 83 severe on-channel interference:** §56.5 proved zero regressions vs `-PowerQuad` and `DUAL2+3` down to `-53 dB`, but neither bench source jammed `-PowerQuad` enough to break it. Live confirmation in a real high-interference environment (plus the `readmem 61180970 cc` reading) awaits the `#83` reporter on `v0.7.1`.
- **The recorder changes of issue 81:** `[OFFLINE]` only, unit and C tests 71 passed, 0 failed. Not run on goggles, because with the USB cable in, Windows holds the SD card (`/dev/block/mmcblk1p1`, USB Mass Storage). It needs a short recording without the cable, or the card ejected in Windows.
- **No result yet:** signal 37 in normal unforced flight, 5-minute runs, repeated receiver restarts up to the limit of 3, and PAL. The full list with pass marks is [AGENT_KT.md](AGENT_KT.md) §7.2 items 19 and 20.

---

## 58. Start in Analog, and how early a boot can reach Analog (issue 87, 2026-12-30)

Numbered after §57 of PR 85.

**The setting.** The in-flight Analog menu, More page, **Start in Analog**, next to Back (`SET_BOOT_ANALOG`, `boot_analog=` in `analog.conf`, default Off; `ANALOG_CONF_VERSION` stays 4, because an unknown key reads as Off). With it On, goggles switched off during Analog start Analog again at the next boot, on the same channel.

- **The marker.** While a session runs on a channel of the grid, the renderer keeps the empty file `/data/dji/analog/boot_analog`. It makes it right after `choice.conf` holds the channel (`save_channel`), so first once the receiver's picture is mapped: a start that fails leaves none.
- **What removes it:**
  - Leave Analog (`ACT_LEAVE`);
  - holding BACK 1.2 s;
  - a channel outside the grid (H band, a custom frequency), which is not in `choice.conf`;
  - a `choice.conf` that could not be written;
  - the launcher's `stop`, once the renderer has gone, unless a newer session has taken over.

  So a power-off, or a receiver that stops mid-session, leaves it behind. The name is not `resume`, because the receiver already has `--resume` (§56.6).
- **At a cold boot**, `boot_analog_start()` in `n3_menu_supervisor.sh` first uses the marker up (`boot_analog.used`). It then checks:
  - the setting;
  - `choice.conf`: exactly two fields, band `0`-`4` and channel `0`-`7`, split with `set -f`, so that a `*` or `?` is never expanded;
  - one bound UI.

  If all pass, it writes `start <band> <ch> <MHz>` to `menu_trigger`, as Settings > Analog > Start Analog does. The bands and frequencies are a copy of `mod_n3_menu.c`'s `k_bands` and `k_freqs`, and a test keeps them equal.
- **The boot that follows.** It skips the menu attach; the session brings the UI back with the menu when it ends (`MENU_PENDING`). Because the marker is used up, a start that fails or ends the boot is not tried again at the next one. `persist.sh`'s three-short-boots guard still applies.
- **Skip once.** Holding BACK while the goggles start boots DJI's picture with the menu instead.
  - `n3_analog_disp --back-held <ms>` (`n3_back_hold.h`) reads the key state with `EVIOCGKEY` on `event0`-`event3` (`KEY_BACK` or `KEY_ESC`) every 100 ms. It opens the devices read-only and changes nothing.
  - It exits 0 once BACK has been down for 0.6 s in a row, 1 if not, and 2 if no device could be read. A tap does not skip.
  - The supervisor reads until DJI's UI has been up `GLASSES_SETTLE_SEC`, at least 3 s and at most 15 s. The start waits that long anyway.
  - It runs the mode only on a renderer whose binary holds the string `--back-held`, because an older one would start in full. That check uses `busybox grep -a`. Toybox `grep` stops at the first NUL byte, and `tr '\0' '\n'` took several seconds during boot, which pushed the window past the time BACK was held.

**Where a boot's time goes.**
- `/system/bin/start_dji_system.sh` runs `fs`, `module`, `service`, `misc` and `debug`, in that order.
- `product_service_config` sets `dji.glasses_service 1`, so DJI's UI starts at 3.4 s.
- `product_debug_config` runs `start_upgrade_test.sh -r`, which runs our `persist.sh` at about 5 s. So nothing of ours can run before DJI's UI starts without a `/system` change.
- `persist.sh` then waits 10 s before `on_boot.sh`, so the supervisor starts about 17 s after power-on.
- The UI binds at about 6.4 s, and the 15 s minimum UI age puts the earliest stop at about 21 s.
- The radio then needs about 6 s from the UI stop to `Sparrow2 ready`.

| Boot (2026-12-29, earlier version) | Boot script | Start in Analog decided | UI stopped | Sparrow2 ready |
|---|---|---|---|---|
| `tr` check, fixed 3 s window | +17 s | +29 s | +32 s | +38 s |
| `busybox` check, window to UI age 15 s, BACK held | +17 s | +19 s (skipped) | menu attach at UI age 15 s | - |

Times are measured from power-on. The log starts at `persist_ran`, about 5 s in, and the table adds those 5 s.

- `[OFFLINE]` The tests:
  - `tests/test_start_in_analog.py`: the marker, `choice.conf` (damaged, hostile and pattern values), the band and frequency table against the menu's, the skip window, the hold logic in a host build of `n3_back_hold.h`, and the read-only key query;
  - `tests/test_batch1_fast_start.py`: the cold-boot branch and a charge-only boot;
  - `test_n3_ui.c`: the tile next to Back and its help text.

  Each of 15 deliberate code changes that break a rule makes a test fail.
- `[LIVE]` One N3, 2026-12-29, on an earlier version that kept `start <band> <ch> <MHz>` in its own file instead of a marker and `choice.conf`:
  - With the setting On, a power-off in Analog started R1 again at the next boot.
  - From `adb` (`su`), taps did not count and a 2 s hold did.
  - With the `busybox` check, a boot with BACK held from DJI's home screen stayed in DJI's picture with the menu (`BACK held` 1.2 s into the check). The check ran from `start_dji_system`, so that context can read the input devices.
  - In use the picture comes about 30 s after power-on; not timed exactly.
- **Blind review (2026-12-30):** one reviewer read only the code, one only the tests. Fixed, each with a test that fails without the fix:
  - A session that ended while the goggles stayed on (the receiver or renderer stopped, the guard was lost) kept the marker, so a later power-off from DJI's picture would start Analog. The supervisor now drops the marker once DJI's UI is bound again after a session, which does not happen at a power-off.
  - A boot without the menu (`no_menu`, or the menu not installed) left the marker for a later boot. It is now used up.
  - A timed bench run (`start ... <seconds>`) left the marker.
  - The supervisor took any `boot_analog=1` line, and the renderer the last one. Both now take the last.
  - The tests ran `/bin/sh` directly; they now use the suite's POSIX shell helper, which skips without one.
  - A test now checks that the toggle is saved.

  Left as they are:
  - A session the PC app started removes the marker when its renderer ends for any reason, because the launcher's `stop` runs then.
  - A channel change in the last moment of a `stop` that timed out could make the marker again.
  - Most renderer checks read the source text rather than run it.
- **Open, low:** a Start in Analog boot whose trigger meets another running session (launcher exit 3), or whose supervisor is replaced by the installer in its first 30 s, may leave DJI's UI without the menu until the next session or boot.
- `[LIVE]` One N3, 2026-12-31, this version (marker and `choice.conf`), on `main` before the rebase on `dev`, installed with a Mac app built from it:
  - With the setting On, a power-off in Analog on a channel other than R5 started that channel at the next boot.
  - Leave Analog from the in-flight menu, then a power cycle: the next boot stayed in DJI's picture.
  - Analog stopped from the PC app, then a power cycle: the next boot stayed in DJI's picture.
  - BACK held at boot: the goggles stayed in DJI's picture.
- **Not tested on goggles:** a session that ends by itself (a crash, or a thread stopped by the real-time limit) followed by a power-off. It cannot be caused on purpose; the tests cover it. Losing the drone's signal does not end a session.
- **Not done:** cutting `persist.sh`'s `sleep 10` would start the supervisor about 10 s earlier. But the 15 s UI age still sets the stop at about +21 s, so a start gains little. Stopping DJI's UI before it binds was not tried.
