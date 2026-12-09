# Safety, Backups & Recovery

DJI Goggles N3 `/vendor` is boot-critical (its `fstab` mounts `/data`, `/blackbox`, and `/cache`). Follow every rule below strictly.

---

## Non-Negotiable Safety Rules

1. **Never modify `/system`, `/boot`, `/recovery`, bootloader, partition tables, or `fstab`.**
2. **Never overwrite stock `/vendor` files** — `/vendor/mod_pc_display.so` and `/vendor/mod_display_hook.so` must remain byte-identical.
3. **Never load experimental mods at boot.** `/vendor/mod_pc_display_exp.so` is a flat file that sits dormant until explicitly launched on demand via `run_pcd_exp.sh`.
4. **Never leave `/vendor` mounted `rw`**, and never disconnect USB or power during a `/vendor` write.
5. **Verify backups and battery (`>= 40%` or charging)** before any `/vendor` write.
6. **Never run `setenforce 0`** or relabel `/vendor` or `/data` directories.

---

## Atomic `/vendor` Push Protocol

OpenN3Display delegates `/vendor/mod_pc_display_exp.so` installation to OpenDJI's `vendor_push.py` two-domain atomic procedure:
1. Pre-flight: verify `vendor.img` + `vendor_2.img` SHA-256 against `manifest.json`, `/vendor` is `ro`, stock UI is up, battery `>= 40%`.
2. Stage bytes to `/data/dji/.vendor_push_stage` via `adb push`.
3. `su`: `mount -o remount,rw /vendor`.
4. `dji_services`: `cp` to `/vendor/.mod_pc_display_exp.so.vendor_push_tmp` → `sync` → atomic `mv` → `chmod 755` → `sync` → `md5sum` → remove stage file.
5. `su`: verify device MD5 == host MD5, verify stock mods unchanged, and `mount -o remount,ro /vendor`.

---

## Recovery Procedures

### Restore Stock Goggle UI (if stream crashes or USB disconnects)
From the GUI, click **Force Restore Stock UI**, or run:
```powershell
adb shell "setprop dji.glasses_service 1"
adb shell "getprop dji.glasses_service; getprop init.svc.dji_glasses"
```
Expected output: `1` and `running`. If USB is unplugged or the receiver hangs, a normal power-cycle of the goggles always restores stock UI cleanly because nothing loads `mod_pc_display_exp.so` at boot.

### Completely Remove `/vendor/mod_pc_display_exp.so`
Use the **Remove Experimental Mod** button in the GUI, or run manually:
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
