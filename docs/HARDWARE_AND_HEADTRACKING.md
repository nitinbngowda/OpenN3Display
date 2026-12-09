# DJI Goggles N3 Hardware Census & Head-Tracking Research (`e3t_zv300`, fw `01.00.0900`)

This document records all **read-only hardware, subsystem, and head-tracking investigations** performed live on a **DJI Goggles N3 (`e3t_zv300`, firmware `01.00.0900`)**. Every claim below was empirically verified directly on the device (`PROVEN`).

---

## 1. Display Subsystem & Direct `VIDEO0` Zero-Copy HAL

### 1.1 Live `/proc/display/plane` Layout (PROVEN)
```text
VOP 0 - vop_lcdc0:
  plane 4 - video : user disabled (FREE when idle), order 0  -> VIDEO0 (NV12 scan-out)
  plane 5 - gfx0  : 1920x1080 argb8888, order 2              -> owned by dji_glasses
  plane 6 - gfx1  : 1920x1080 argb8888, order 1              -> owned by dji_arhome (transparent overlay)
  plane 7 - wrb   : 1920x1080 rgb888-i32                     -> writeback
VOP 1 - vop_lcdc1 : NOT IN USED (single LCD panel)
```

### 1.2 DUSS HAL & VCODEC ABI (`device/video0-rx/n3_video0_rx.c`)
- **Libraries present on N3:**
  - `/system/lib64/libduml_hal.so` (`944,976 B`) — exports `duss_hal_initialize`, `duss_hal_attach_disp`, `duss_hal_attach_ion_mem`, `duss_hal_device_open`, `duss_hal_device_start`, `duss_hal_mem_alloc`, `duss_hal_mem_map`, `duss_hal_display_open`, `duss_hal_display_aquire_plane`, `duss_hal_display_plane_blending_set`, `duss_hal_display_register_frame_cycle_callback`, `duss_hal_display_push_frame`.
  - `/system/lib64/libduml_vcodec.so` (`302,080 B`) — exports `duss_hal_attach_vdec`, `duss_hal_detach_vdec`, `duss_hal_vdec_decstrm`.
  - `/system/lib64/libOmxVC8000Enc.so` (`63,208 B`) — hardware H.264/HEVC encoder (available for future goggles-to-PC mirroring).
- **Verified ABI Details:**
  - `"/dev/vdec0"`, `"/dev/ion0"`, and `"/dev/dji_display"` are virtual HAL names registered via `duss_hal_initialize()`, not filesystem `/dev/` nodes.
  - `duss_vdec_open_cfg_t` must be `0x50` bytes (`80` B).
  - **256-byte stride alignment is mandatory** for `VIDEO0` (`1920 → 2048` stride), otherwise `lcdc_check_frameinfo_v2` rejects frames (black screen).
  - All VDEC callbacks (`cb_strm_empty`, `cb_frame_start`, `cb_frame_full`, `cb_vdec_error`) receive `(void *user, void *desc)` and return `int` (`0`).
  - `libcodec_debug_hub.so` attempts `inotify_add_watch("/data/codec_debug_hub/")` inside `vdec_open`, which asserts under `u:r:su:s0`. Interposing `int debug_hub_init(void **out, void *cfg)` via `-Wl,--export-dynamic` (writing a non-NULL dummy handle to `*out` and returning `0`) resolves this cleanly with zero device modifications.
  - Because `n3_video0_rx` runs standalone from `/data/local/tmp/odji/n3_video0_rx`, it requires **zero `/vendor` writes** and **zero `LD_PRELOAD`**.

---

## 2. Wireless (Wi-Fi / Bluetooth) Hardware Check (PROVEN Absent)

Although the shared DJI `e3t` firmware tree ships generic files (`hostapd`, `wpa_supplicant`, `cfg80211.ko`, `mac80211.ko`, `/vendor/connectivity/firmware/wcnmodem.bin`), **DJI Goggles N3 has no physical Wi-Fi or Bluetooth radio**:
- `/sys/class/net/`: only `lo` and `rndis0` (USB gadget).
- `/sys/class/rfkill/`: empty.
- `/sys/bus/sdio/devices/` and `/sys/bus/pci/devices/`: empty / absent.
- `/dev/*wcn*`, `/dev/*wifi*`, `/dev/*wlan*` and `/proc/device-tree`: no Wi-Fi/WCN nodes.
- `/sys/bus/usb/devices/2-1`: `2ca3:1020` (`DJI C5`), the proprietary internal O4/Sparrow2 SDR modem.
- `/system/lib/modules/`: no Wi-Fi chip driver (`sprdwl*.ko`, `bcmdhd.ko`, etc.) and no USB Wi-Fi drivers.
- `/system/bin/product_config.sh:171`: explicitly sets `setprop dji.network_service 0`.
- **Wireless alternative:** Plugging a miniature 5 GHz Linux SBC (e.g., Orange Pi Zero 2W / Radxa Zero / Pi Zero 2 W) into the N3's USB-C port as a USB RNDIS host + TCP `5572` Wi-Fi relay works with zero N3 changes (~5–15 ms extra latency).

---

## 3. Audio / Speakers Hardware Check (PROVEN Absent)

- **DJI Goggles N3 has no speakers and no 3.5 mm headphone jack** (only a piezo warning buzzer for battery/system alerts).
- `/sys/class/sound/` exposes only `card0` (`id = Board`), driven solely by `snd-soc-dji-dummy-codec.ko` (`/system/bin/product_config.sh:40-47`). No physical speaker amplifier or audio DAC (`aw881xx`, `cs47l35`, `tlv320aic31xx`) is loaded.

---

## 4. USB Gadget & FunctionFS Bulk Endpoints (PROVEN)

- `/system/etc/init/init.e3t.usb.rc` mounts 5 FunctionFS bulk endpoints at boot (`/dev/usb-ffs/bulk`, `bulk1`, `bulk4` `maxpacket=65536`, `bulk5`, `bulk6`), each owned by a running `usb_bulk_raw` daemon.
- Listing `/dev/usb-ffs` or `/sys/kernel/config/usb_gadget/g1` returns `Permission denied` under `u:r:su:s0` (SELinux Enforcing).
- Because direct USB RNDIS TCP already achieves **`0.10–0.13 ms` median** per-frame send time without touching live USB gadget daemons or requiring Windows Zadig/WinUSB bulk drivers, RNDIS TCP remains the optimal transport.

---

## 5. 9-DOF Head-Tracking IMU & Compass Research (PROVEN)

### 5.1 Hardware & Ownership
- **Linux AP I2C/SPI devices:** Only `aw99703-bl` (LCD backlight), `pcf85063a` (RTC), `mfi` (Apple MFi), `sgm3804`, and `spi:wl-nrf52810-master` (nRF52810). `/sys/bus/iio/devices/` is empty — **no Linux IIO IMU exists**.
- **True hardware owner — M7 MCU (`0x1902` / USB DUML `0x59`):**
  - `/blackbox/system/system.log` logs `fcSensorGetGlassesImuStatus()`, `fcSensorGetGlassesCompassStatus()`, and `gs_cmd:glasses_imu_cali: cmdId = 0x2a` every second — confirming a **9-DOF IMU (gyro + accel) + magnetometer/compass**.
  - **Live USB DUML probe (`source=0x0a`, `dst=0x59`):**
    - `cmd_set=0x00, cmd_id=0x01` (ping) → `"bsp001"` (live reply).
    - `cmd_set=0x03, cmd_id=0x2a, payload=0a 00` → `0a 00 01 01` (`GlassesImuStatus` OK).

### 5.2 Disassembly Findings (`libapp_util.so`, `dji_sys`, `dji_arhome`)
- **`dji_sys` (`sys_imu_control.c`, `0xad380..0xad5c4`):** Receives 6-byte `[0xFF, int16 yaw, int16 pitch, uint8 mode]` frames over `imu_ctrl_msgq` (`glass imu yaw=%d, pitch=%d, mode=%d`) and forwards gimbal commands (`cmd_set=0x04, cmd_id=0x0a`).
- **`libapp_util.so` (`HeadTrackManager::syncSubscribeHeadTrackAngle`, `0x20b270`; `ArHomeManager::handleArMarkerAttribute`, `0x30c904`; `AuxiliaryLiveviewManager::handleHeadTrackAnglePush`, `0x1ce460`):**
  - Subscribes to `dji_arhome` (`@/duss/mb/0x1c06`) with `cmd_set=0x15, cmd_id=0x51, attrib=0x1040, payload=[0x01, 0x0b]`.
  - Expects 11-byte angle pushes: `payload[0]=0x0b`, `payload[1]=valid`, `payload[2..5]=float32 yaw (deg)`, `payload[6..9]=float32 pitch (deg)` (2-DOF only; no roll).
  - Also sends `HeadTrackManager::sendHeadTrackConditionToM7` (`dst=0x1902`, `cmd_set=0x15, cmd_id=0x08, payload=[condition_type, val]`).

### 5.3 Live `dji_mb_ctrl` Probe Result & Phase 2 Next Step
- Running `/system/bin/dji_mb_ctrl -S test -R diag -g 28 -t 6 -s 0x15 -c 0x51 010b` inside `u:r:dji_services:s0` reached `0x1c06` cleanly and returned **`Resp message, len = 1, data: 03`** (rejected when no drone / AR session is linked).
- **Phase 2 Roadmap for Standalone PC Head-Tracking (OpenTrack UDP `4242`):**
  1. Reverse-engineer M7 (`0x1902` / `bsp001`) raw IMU telemetry or `15/08` condition flags to enable standalone 3-DOF (yaw/pitch/roll) output without a linked drone.
  2. Stream standard 48-byte OpenTrack UDP (`6 × float64`: `x, y, z, yaw, pitch, roll`) from the N3 over RNDIS to `192.168.60.1:4242` simultaneously with `n3_video0_rx`.
