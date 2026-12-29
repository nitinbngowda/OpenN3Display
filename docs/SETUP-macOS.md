<!-- SPDX-License-Identifier: MIT -->
# Running OpenN3Display from macOS

This guide covers driving the **5.8 GHz Analog receiver** on a DJI Goggles N3
(`e3t_zv300`, firmware **`01.00.0900`** only) from an **Apple-silicon or Intel Mac**.
It is a community addition; the project is unofficial and not connected to DJI.
Use at your own risk and read [SAFETY.md](SAFETY.md) first.

> [!IMPORTANT]
> **PC screen streaming is Windows-only** — the sender uses DXGI desktop capture
> and NVENC/QSV/AMF, none of which exist on macOS (`gpu_probe.py` is the only
> Windows-only module in the package). **Analog FPV, however, works fully from a
> Mac**, because the whole analog video path (radio → `s2_sdr_daemon` → shared
> memory → `n3_analog_disp` → display) runs *on the goggles*. The Mac only carries
> `adb`/DUML control traffic, so even a USB-2 cable is fine.

Everything below was verified end-to-end on an M-series Mac against fw `01.00.0900`
(build `29024`, module `ZV300_E3T v10.00.59.41`): live Raceband video at 60 fps,
zero `/vendor` writes for the receive path.

---

## 0. Prerequisites

- DJI Goggles N3 on firmware **`01.00.0900`** (`Settings → About`). **Do not**
  update to `01.00.1000+` — that closes the root the project relies on.
- `Settings → About → OTG Wired Connection` = **OFF**.
- macOS with [Homebrew](https://brew.sh), Python **3.10+**, and a USB-C cable.
- The OpenDJI root tooling (MIT), which provides the DUML client and the
  `dji_blackbox` root entry used to turn on ADB. Clone it next to this repo:
  `git clone https://github.com/LAP87/OpenDJI.git`

```sh
brew install libusb android-platform-tools      # libusb + adb
python3 -m venv ~/.venv/n3 && source ~/.venv/n3/bin/activate
pip install pyusb                                # DUML transport needs PyUSB
pip install -e .                                 # install the openn3display CLI from this repo
```

If PyUSB can't find libusb at runtime, export its path (Homebrew on Apple silicon):

```sh
export DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib
```

---

## 1. Enable session root ADB (from macOS)

The goggles boot without ADB. On Windows the app flips it on over USB; on macOS
you do the same with OpenDJI's `dji_blackbox` root entry. Because macOS will not
let a normal process claim the goggles' DUML interface (`libusb` returns
`Errno 13`), this **one step needs `sudo`** (it is the only step that does):

```sh
sudo DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib \
  python3 /path/to/OpenDJI/tools/duml/exp_blackbox_rce.py \
  --cmd "foo;setprop service.adb.root 1;(sleep 1;setprop sys.usb.config none;sleep 1;setprop sys.usb.config rndis,mass_storage,bulk,acm,adb)&" \
  --send --yes
```

A reply of `00` (or `e8`) means it worked. After ~6 s:

```sh
adb kill-server; adb start-server
adb devices -l          # should list e3t_zv300
adb shell id            # uid=0(root) ... u:r:su:s0
```

Once ADB is up, **no further `sudo` is needed** — everything else goes over `adb`,
and even your Mac's own shell can drive it via the running `adb` server. Session
ADB is wiped by a reboot (re-run this step after each power cycle, or install
Persistent Root in step 5).

---

## 2. Verify firmware and back up `/vendor`

```sh
adb shell 'getprop ro.product.device; getprop ro.build.version.incremental'
# expect: e3t_zv300  /  29024

openn3display backup-vendor --backup-dir ~/n3-backup
openn3display verify-backups --backup-dir ~/n3-backup
```

> [!NOTE]
> The CLI's default `backup_dir` is the Windows path `C:\n3-backup`, which on
> macOS becomes a literal folder in your current directory. **Always pass
> `--backup-dir ~/n3-backup`** (an absolute path). The menu installer reads the
> *config* default, so also set it there (see the helper script) or keep the
> backup where it looks.

---

## 3. The DC-tracker fix (required for a start after a power-on)

This is the one non-obvious gotcha on macOS (and on some units generally). The DC
tracker shipped on by default on 2026-12-16 and is documented as **untested for a
"start after a power-on"** (ANALOG_RESEARCH.md §33.7). On an N3 that has been power
cycled, leaving it on makes the receiver fail to stream:

```
s2_sdr_daemon: fast diversity probe USB error — reconnecting Sparrow2...
s2_sdr_daemon: stream USB error (site=3 rc=-19 got=0/0)
```

…i.e. the radio hooks and answers control commands, the renderer comes up, but the
IQ stream delivers zero bytes → a **black screen with no snow**, then it reverts.
The fix is to disable the tracker before starting:

```sh
adb shell ': > /data/local/tmp/odji/no_dcfit'
```

With `dcfit=0` the stream locks immediately and holds at 60 fps. The helper script
below always creates this marker before `start`. The marker lives under
`/data/local/tmp` and is wiped on reboot — recreate it each boot, or add it to the
boot hook (`/data/dji/on_boot.sh`) so Persistent Root restores it.

---

## 4. Install the analog bundle, menu and Persistent Root

The receive bundle is a **zero-`/vendor`-write** install under `/data/dji/analog`.
The optional on-goggles **Settings → Analog** menu and boot persistence are the
only parts that touch `/vendor` (atomically) and `/cache/upgrade_test`:

```sh
openn3display analog-install        # stage + verify bundle to /data (no /vendor)
openn3display install-persist       # boot persistence in /cache/upgrade_test (no /vendor)
openn3display analog-install-menu   # Settings → Analog menu (atomic /vendor write; needs a verified backup)
# or all three at once:
openn3display analog-update
```

`analog-install-menu`/`analog-update` refuse to touch `/vendor` without a verified
backup in the config `backup_dir`, so do step 2 first.

Once ADB is up (step 1), these steps do **not** need `sudo` — they drive the
device over the existing root-ADB session. Keep `auto_enable_adb: false` in
`~/.openn3display/settings.json` so the CLI doesn't try to re-run the RCE while
ADB is already connected.

> [!IMPORTANT]
> **macOS: run `analog-install-menu` resiliently.** Installing the menu stops the
> goggles UI and makes several `dji_services` DUML calls; each one re-enumerates
> USB and briefly leaves ADB stuck in the **`offline`** state. `adb get-state`
> alone never clears that — an explicit **`adb reconnect offline`** does. Without
> that recovery the install aborts with `adb: device offline` or
> *"menu helper did not come online"* (this is the real cause of the N3 menu
> "fragility" in issue #6 on macOS — a transport hiccup, not a brick). The install
> is **atomic**: the on-device guard force-remounts `/vendor` read-only on any
> disconnect/timeout, so a failed attempt leaves the goggles bootable and stock
> (only inert extra files in `/vendor`), clearable with `analog-remove-menu`. See
> the Troubleshooting row below for the fix; once it's in place the menu + boot
> persistence install cleanly and survive power-cycles.

---

## 5. Use it

```sh
openn3display analog-scan                 # sweep Raceband R1–R8 for your VTX
openn3display analog-start --band R --ch 1
openn3display analog-tune  --band R --ch 4
openn3display analog-stop                 # restores the stock O4 UI
```

Remember step 3: if you power-cycled the goggles, recreate the `no_dcfit` marker
before `analog-start` (the helper script does this for you).

**Untethered (no Mac):** with Persistent Root + the menu installed, just power on
the goggles — `persist.sh` re-enables root ADB, `on_boot.sh` re-stages the
binaries and launches the menu supervisor, and **Settings → Analog** appears in
the goggles UI. Toggle it there to start/stop analog with no Mac attached. The
Mac is then only needed to change firmware, re-image, or uninstall. (`no_dcfit`
persists on `/data`, so the on-goggles start gets the DC-tracker fix too.)

---

## Startup time

A cold `analog-start` → video takes roughly **9 s**, spent on:

| Stage | ~time | notes |
|---|---|---|
| Stop the DJI O4 UI (clean display handoff) | ~1.7 s | required |
| Sparrow2 re-stage (`lk_load` stages 12 radio images → hook → re-enumerate) | ~3–4 s | the biggest cost |
| Daemon start + diversity probe + DMA lock | ~3 s | — |

The **first start after a power-on is unavoidably the slow one** (cold radio).
The re-stage dominates and is paid on *every* start because `stop` reverts the
Sparrow2 to stock O4. `rf_switch` already has a fast path — if the hook is still
live it logs `hook already active` and skips the re-stage — so **staying in
analog (not reverting on stop) makes subsequent starts ~3–4 s faster**. A
"stop but keep the hook" mode would be a worthwhile upstream addition for
analog-only sessions (digital O4 stays unavailable until a revert or reboot).

## Troubleshooting

| Symptom | Cause / fix |
|---|---|
| `TypeError: unsupported operand type(s) for \|` | Python < 3.10. Use 3.10+ (`brew install python`). |
| `USBError: [Errno 13] Access denied` claiming MI4 | macOS needs root to claim the DUML interface — run the step-1 command with `sudo`. |
| `No backend available` / libusb not found | `export DYLD_FALLBACK_LIBRARY_PATH=/opt/homebrew/lib`. |
| Black screen, no snow, `got=0/0`, reverts to DJI | DC tracker — create `/data/local/tmp/odji/no_dcfit` (step 3). |
| `adb` doesn't see the goggles after step 1 | Wait ~6 s, `adb kill-server && adb start-server`; re-plug if needed. |
| Menu install aborts: `adb: device offline` / *"menu helper did not come online"* | The UI-stop/`dji_services` DUML cycle left ADB stuck `offline`. Clear it with **`adb reconnect offline`** (then `adb reconnect`, then `adb kill-server && adb start-server`). `shell()` needs to retry transport errors this way through the whole install; `wait_for_adb_ready` polling `get-state` is not enough. Run the install in the background — with the retries it takes a few minutes, not 120 s. |
| `persist-status` / `analog-status` print wrong state *or* knock ADB offline | Those read via `dji_services`, which cycles USB off the ADB interface on macOS. Verify with direct ADB reads instead: `pgrep -f n3_menu_supervisor`, `sha256sum /vendor/mod_n3_menu.so`, `cat /data/local/tmp/odji/n3_menu.log` (expect *"mod_n3_menu initialized cleanly"*), `grep ' /vendor ' /proc/mounts` (expect `ro`). `/cache/upgrade_test` files read as *"Permission denied"* from the ADB `su` context — that means they **exist** (SELinux-protected), i.e. Persistent Root is armed. If ADB drops, power-cycle to let `persist.sh` re-enable it. |
| `adb reboot` does nothing / `reboot: Success` but no reboot | `adb reboot` and `setprop sys.powerctl` are blocked on N3. **Physically power-cycle** (hold power off, then on) to reboot; Persistent Root re-enables root ADB on the next boot. |
| Device held by `DJIService` (`USBError` on step 1, `UsbExclusiveOwner … DJIService`) | Quit **DJI Assistant 2** first — it claims the goggles' USB interface exclusively. |
| Analog never locks even with a signal | Confirm your drone's VTX channel on known-good goggles; the receiver needs a live carrier to lock. |

See [SETUP.md](SETUP.md) for the Windows workflow and [SAFETY.md](SAFETY.md) for
backups and recovery.
