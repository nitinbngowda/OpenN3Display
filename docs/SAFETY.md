# Safety, Backups & Recovery

> **Good news:** OpenN3Display's default **`VIDEO0 Zero-Copy` backend (`n3_video0_rx`)** runs 100% from `/data/local/tmp/odji/` and makes **ZERO writes to `/vendor` or any persistent partition**. A reboot leaves zero trace on your goggles.

The rules below apply if you choose to use the optional legacy **`OMX` backend** (`/vendor/mod_pc_display_exp.so`). DJI Goggles N3 `/vendor` is boot-critical (its `fstab` mounts `/data`, `/blackbox`, and `/cache`). Follow every rule strictly.

---

## Non-Negotiable Safety Rules

1. **Never modify `/system`, `/boot`, `/recovery`, bootloader, partition tables, or `fstab`.**
2. **Never overwrite stock `/vendor` files** — `/vendor/mod_pc_display.so` and `/vendor/mod_display_hook.so` must remain byte-identical.
3. **Never load experimental mods at boot.** `/vendor/mod_pc_display_exp.so` is a flat file that sits dormant until explicitly launched on demand via `run_pcd_exp.sh`.
4. **Never leave `/vendor` mounted `rw`**, and never disconnect USB or power during a `/vendor` write.
5. **Verify backups and battery (`>= 40%` or charging)** before any `/vendor` write.
6. **Never run `setenforce 0`** or relabel `/vendor` or `/data` directories.

---

## Atomic `/vendor` Push Protocol & Built-In Safety Guards

OpenN3Display enforces five automated safety guards before any `/vendor` write:
1. **Offline ELF64/AArch64 Validation (`elf_validate.py`):** Verifies `ELF64`, little-endian, `AArch64`, `ET_DYN`, no `PT_INTERP`/`DF_1_PIE`, and exported `odji_mod_entry` before any ADB or `/vendor` I/O.
2. **Fail-Closed Active-Mapping Guard (`find_mapped_pids`):** Refuses to replace or delete `/vendor/mod_pc_display_exp.so` if any live process maps it (or if `/proc` inspection fails), preventing `mount -o remount,ro /vendor` `EBUSY` failures.
3. **Existing-Mod Skip Check:** If `/vendor/mod_pc_display_exp.so` already exists with the exact bundled MD5, `/vendor` is not touched at all.
4. **Atomic Read-Only Backup (`backup_vendor_partitions`):** Streams `vendor` and `vendor_2` via `adb exec-out` to `.tmp` files, verifies SHA-256 against the device, and atomically replaces `vendor.img`, `vendor_2.img`, and `manifest.json`.
5. **Exception-Safe Two-Domain Push (`vendor_push.py`):** Pre-flight (backups OK, `/vendor` `ro`, stock UI up, battery `>= 40%`) → stage to `/data/dji/.vendor_push_stage` → `su` `remount,rw` → `dji_services` atomic `cp → sync → mv → chmod 755 → sync → md5sum` → `su` verify MD5 + stock mods unchanged → `finally: mount -o remount,ro /vendor`.

---

## Recovery Procedures

### Restore Stock Goggle UI (if stream crashes or USB disconnects)
From the GUI, click **Restore Stock UI**, or run:
```powershell
adb shell "setprop dji.glasses_service 1"
adb shell "getprop dji.glasses_service; getprop init.svc.dji_glasses"
```
Expected output: `1` and `running`. If USB is unplugged or the receiver hangs, a normal power-cycle of the goggles always restores stock UI cleanly because nothing loads `mod_pc_display_exp.so` or `n3_video0_rx` at boot.

### Persistent Root (`/cache/upgrade_test`) Safety, Backups & Recovery
**Session ADB vs. Persistent Root:**
- **Session ADB (default):** Volatile RAM-only trigger over USB `MI_04` — leaves zero files on the goggles and clears completely on every reboot.
- **Persistent Root (privileged opt-in):** Writes self-rearming `/cache/upgrade_test/persist.sh` + trigger files (`UP_INFO_BLK_UP_TEST_SAVED_CMD`, `upgrade_info`) verified specifically for **DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`)** — **zero `/vendor` or `/system` writes and zero `devmem`**.

**Safety & Verification:**
1. **Firmware Check & Pre-Install Backup:** Before writing, OpenN3Display verifies `e3t_zv300` / `01.00.0900` compatibility and snapshots any existing `/cache/upgrade_test/` trigger files into `~/.openn3display/persist-backups/<timestamp>/` (with `manifest.json` + `RECOVERY.txt`).
2. **Post-Install Reboot Verification:** After installing, reboot your goggles once untethered, reconnect USB-C, and run `openn3display persist-status` (or **Refresh Status**) to confirm `ARMED` and a fresh `rearmed_boot_*` entry in `persist.log`.
3. **1-Click Uninstall:** Click **Uninstall** under **Persistent Root** in the **Device** tab, or run:
```powershell
openn3display uninstall-persist
```
4. **Recovery if `/cache` is formatted or DJI firmware updates:** If `/cache` is wiped or a future DJI firmware update changes `upgrade_test` behavior, the goggles simply boot 100% stock (never bricking `/vendor` or `/system`). Do **not** re-install Persistent Root on an unverified firmware version until `device/compatibility.json` is updated.

### Optional Native DJI `Settings → Analog` Menu (`/vendor/mod_n3_menu.so` & `/vendor/odji_*`) Safety & Removal
PC-tethered 5.8 GHz Analog mode runs 100% from `/data/dji/analog/` with **zero `/vendor` writes**. Only the optional standalone native DJI **`Settings → Analog`** menu writes `/vendor/mod_n3_menu.so` (16 KB) plus 4 flat helper binaries (`/vendor/odji_die_probe`, `/vendor/odji_s2_usb3_ctl`, `/vendor/odji_s2_sdr_daemon`, `/vendor/odji_n3_analog_disp`, ~395 KB total, required so cold-boot `u:r:start_dji_system:s0` can execute them under N3 Enforcing SELinux without a PC — never touching any stock `.so`):
- **Pre-write checks:** Offline ELF64/AArch64 validation (`elf_validate.py`), battery `>= 40%`, graceful `setprop dji.glasses_service 0` → `SIGTERM` stop before install, atomic `cp → sync → mv → chmod 755 → sync`, guaranteed `finally: mount -o remount,ro /vendor` + `_vendor_is_ro()` verification, and MD5 + `0x1c00` bind verification (auto-restores stock UI on any failure).
- **Runtime failsafes:** Instant kill switch (`touch /data/local/tmp/odji/no_menu` disables all hooks on next launch) + 3-restart crash guard (if `dji_glasses` restarts 3 times within 30s, hooks automatically stand down to 100% stock UI) + stale-PID fallback to `setprop dji.glasses_service 1`.
- **1-click removal:** Click **Remove Menu** in the **Analog** tab, or run `openn3display analog-remove-menu` (removes `/vendor/mod_n3_menu.so` and all `/vendor/odji_*` files, verifies removal + `/vendor` `ro`, and restores 100% stock DJI UI).

### Completely Remove `/vendor/mod_pc_display_exp.so` (Legacy OMX Users Only)
The current GUI never writes to `/vendor`. If you previously installed the optional OMX mod via CLI, remove it via `ModManager` or manually:
```powershell
adb shell "mount -o remount,rw /vendor"
# Remove only mod_pc_display_exp.so inside dji_services (via OpenDJI RCE helper)
# Then immediately remount ro:
adb shell "mount -o remount,ro /vendor && mount | grep ' /vendor ' && ls -la /vendor/mod_*.so"
```
Also clean optional scratch files if desired:
```powershell
adb shell "rm -rf /data/local/tmp/odji/run_pcd_exp.sh /data/local/tmp/odji/pc-display.lock /data/local/tmp/odji/pc-display-arm"
```
