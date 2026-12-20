# Safety, Backups & Recovery

> **Good news:** OpenN3Display's default **`VIDEO0 Zero-Copy` backend (`n3_video0_rx`)** runs 100% from `/data/local/tmp/odji/` and makes **ZERO writes to `/vendor`, `/system` or `/cache`**. Nothing of it starts at boot. The receiver and its log stay in that folder until you uninstall.

The rules below apply to everything that does write to `/vendor`: the optional **Settings > Analog** menu (part of **Install** in the app) and the legacy **`OMX` backend** (`/vendor/mod_pc_display_exp.so`, command line only). DJI Goggles N3 `/vendor` is boot-critical (its `fstab` mounts `/data`, `/blackbox`, and `/cache`). Follow every rule strictly.

---

## Non-Negotiable Safety Rules

1. **Never modify `/system`, `/boot`, `/recovery`, bootloader, partition tables, or `fstab`.**
2. **Never overwrite stock `/vendor` files** — `/vendor/mod_pc_display.so` and `/vendor/mod_display_hook.so` must remain byte-identical.
3. **Never load the OMX mod at boot.** `/vendor/mod_pc_display_exp.so` is a flat file that sits dormant until explicitly launched on demand via `run_pcd_exp.sh`.
4. **Never leave `/vendor` mounted `rw`**, and never disconnect USB or power during a `/vendor` write.
5. **Verify backups and battery (`>= 40%` or charging)** before any `/vendor` write.
6. **Never run `setenforce 0`** or relabel `/vendor` or `/data` directories.

---

## Atomic `/vendor` Push Protocol & Built-In Safety Guards

OpenN3Display enforces five automated safety guards before any `/vendor` write:
1. **Offline ELF64/AArch64 Validation (`elf_validate.py`):** Verifies `ELF64`, little-endian, `AArch64`, `ET_DYN`, no `PT_INTERP`/`DF_1_PIE`, and exported `odji_mod_entry` before any ADB or `/vendor` I/O.
2. **Fail-Closed Active-Mapping Guard (`find_mapped_pids`):** Refuses to replace or delete `/vendor/mod_pc_display_exp.so` if any live process maps it (or if `/proc` inspection fails), preventing `mount -o remount,ro /vendor` `EBUSY` failures.
3. **Existing-Mod Skip Check:** If `/vendor/mod_pc_display_exp.so` already exists with the exact bundled MD5, `/vendor` is not touched at all.
4. **Atomic Read-Only Backup (`backup_vendor_partitions`):** Streams `vendor` and `vendor_2` via `adb exec-out` to `.tmp` files and verifies SHA-256 against the device. Only when both are good are `vendor.img`, `vendor_2.img` and `manifest.json` put in place, together. A complete backup that is already in the folder is kept.
5. **Exception-Safe Two-Domain Push (`vendor_push.py`):** Pre-flight (backups OK, `/vendor` `ro`, stock UI up, battery `>= 40%`) → stage to `/data/dji/.vendor_push_stage` → `su` `remount,rw` → `dji_services` atomic `cp → sync → mv → chmod 755 → sync → md5sum` → `su` verify MD5 + stock mods unchanged → `finally: mount -o remount,ro /vendor`.

---

## Recovery Procedures

### Restore Stock Goggle UI (if stream crashes or USB disconnects)
On the **Device** page, click **Restore** next to **DJI screen**, or run `openn3display restore`. Both bring back **Settings > Analog** too, if it is installed. Without the app, and only while the goggles show no DJI screen (with the Analog menu running, this would start a second one):
```powershell
adb shell "setprop dji.glasses_service 1"
adb shell "getprop dji.glasses_service; getprop init.svc.dji_glasses"
```
Expected output: `1` and `running`. If the PC link drops, the receiver brings the DJI screen back by itself, with Settings > Analog if it is installed: after 3 s when the connection closes, or about 15 s when it goes silent. If USB is unplugged or the receiver hangs, a normal power-cycle of the goggles always restores stock UI cleanly because nothing loads `mod_pc_display_exp.so` or `n3_video0_rx` at boot.

### Persistent Root (`/cache/upgrade_test`) Safety, Backups & Recovery
**Session ADB vs. Persistent Root:**
- **Session ADB (default):** Volatile RAM-only trigger over USB `MI_04` — leaves zero files on the goggles and clears completely on every reboot.
- **Persistent Root (privileged opt-in):** Writes self-rearming `/cache/upgrade_test/persist.sh` + trigger files (`UP_INFO_BLK_UP_TEST_SAVED_CMD`, `upgrade_info`) verified specifically for **DJI Goggles N3 (`e3t_zv300`, fw `01.00.0900`)** — **zero `/vendor` or `/system` writes and zero `devmem`**.

**Safety & Verification:**
1. **Firmware Check & Pre-Install Backup:** Before writing, OpenN3Display verifies `e3t_zv300` / `01.00.0900` compatibility and snapshots any existing `/cache/upgrade_test/` trigger files into `~/.openn3display/persist-backups/<timestamp>/` (with `manifest.json` + `RECOVERY.txt`).
2. **Post-Install Reboot Verification:** After installing, reboot your goggles once untethered, reconnect USB-C, and run `openn3display persist-status` (or click **Check again** on the **Device** page) to confirm `ARMED` and a fresh `rearmed_boot_*` entry in `persist.log`.
3. **Uninstall:** Persistent Root is the shared cold-start service for the Analog and Digital goggles menus. Uninstalling either feature keeps it while the other remains installed. Uninstalling the last feature removes it automatically; **Uninstall everything** removes it together with every other app file. To remove only Persistent Root, run:
```powershell
openn3display uninstall-persist
```
4. **Repeated short boots:** the script arms the next boot straight away. If three boots in a row end within about 20 s, it waits 8 s before it arms again, so a start that keeps failing ends in a stock boot.
5. **Recovery if `/cache` is formatted or DJI firmware updates:** If `/cache` is wiped or a future DJI firmware update changes `upgrade_test` behavior, the goggles simply boot 100% stock (never bricking `/vendor` or `/system`). Do **not** re-install Persistent Root on an unverified firmware version until `device/compatibility.json` is updated.

### Optional Native DJI `Settings → Analog` Menu (`/vendor/mod_n3_menu.so` & `/vendor/odji_*`) Safety & Removal
PC-tethered 5.8 GHz Analog mode runs 100% from `/data/dji/analog/` with **zero `/vendor` writes**. Only the optional standalone native DJI **`Settings → Analog`** menu writes `/vendor/mod_n3_menu.so` plus flat helper binaries (`/vendor/odji_die_probe`, `/vendor/odji_s2_usb3_ctl`, `/vendor/odji_s2_sdr_daemon`, `/vendor/odji_n3_analog_disp`, `/vendor/odji_n3_lk_load`, required so cold-boot `u:r:start_dji_system:s0` can execute them under N3 Enforcing SELinux without a PC — never touching any stock `.so`):
- **Pre-write checks:** `device/compatibility.json` hardware/firmware compatibility check, verified `/vendor` partition backups (`C:\n3-backup`), offline ELF64/AArch64 validation (`elf_validate.py`), battery `>= 40%`, graceful `setprop dji.glasses_service 0` → `SIGTERM` stop before install, two-phase transactional staging + rollback, guaranteed `finally: mount -o remount,ro /vendor` + `_vendor_is_ro()` verification, and SHA-256/MD5 + `0x1c00` bind verification (auto-restores stock UI on any failure).
- **Interrupted install or removal:** the goggles own the `/vendor` write window. A guard script on the device remounts `/vendor` read-only when the PC reports it is done or after 180 s, and it ignores the hangup when the PC sleeps, adb restarts or the cable is pulled. The old files stay next to the new ones as `/vendor/.odji_prev_*` until the new state passes its SHA-256 and UI checks. If a change was cut off, click **Repair** (or **Uninstall**) in the app, or run `openn3display analog-update`: the app first finishes the old change if it had been verified, or rolls it back if not. The interrupted cases are covered by offline tests and have not been tried on hardware. If the goggles lose power during the window, `/vendor` is mounted read-only again at the next boot.
- **No change while Analog runs:** menu changes are refused while an Analog or DVR process, its PID file or a fresh `analog.status` is present, and the app window will not close during a `/vendor` change.
- **DVR storage reserve guard:** On-goggles recording enforces `SYS_statfs` free-space reserves (`>= 256 MiB` free on the SD card; without a card nothing is recorded) and cleanly finalizes clips before cutoff or daemon exit.
- **Folder label:** If the goggles' security policy blocks root from `/data/local/tmp`, the app changes the SELinux label of that folder, and of its own files in it, from `shell_data_file` to `system_data_file` (the label of the rest of `/data`). Nothing in `/vendor` or `/system` changes, and by the firmware's policy no DJI program loses access. Uninstall doesn't change the label back.
- **Runtime failsafes:** Instant kill switch (`touch /data/local/tmp/odji/no_menu` disables all hooks on next launch) + 3-restart crash guard (if `dji_glasses` restarts 3 times within 30s, hooks automatically stand down to 100% stock UI) + stale-PID fallback to `setprop dji.glasses_service 1`.
- **Updates of `/data/dji/analog`:** the new files are copied next to the old ones and checked by SHA-256 before anything is switched. The old files stay until the new menu has passed its checks, and go back if the switch fails. If the cable is pulled in between, the next install finishes or undoes the change first. The interrupted cases are covered by offline tests and have not been tried on hardware.
- **Removal:** `openn3display analog-remove-menu` removes only the menu. **Uninstall** in the app (`openn3display analog-uninstall-all`) does everything: stop active Analog, remove `/vendor/mod_n3_menu.so`, `/vendor/odji_*`, `/data/dji/analog/`, `/data/dji/on_boot.sh`, and `/cache/upgrade_test/persist.sh`, verify `/vendor` `ro`, and restore 100% stock DJI UI.

### Completely Remove `/vendor/mod_pc_display_exp.so` (Legacy OMX Users Only)
The app never installs this file. If you installed it from the command line, **Uninstall** in the app removes it together with everything else, and so does:
```powershell
openn3display analog-uninstall-all
```
Then check that `/vendor` is read-only and that only the stock mods are left:
```powershell
adb shell "mount | grep ' /vendor '; ls -la /vendor/mod_*.so"
```
