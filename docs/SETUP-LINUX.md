# Running OpenN3Display on Linux

The Python host and the on-goggles Analog FPV feature run on Linux unchanged — the
device path is driven entirely over `adb` and the OpenDJI DUML USB helper, both of
which are cross-platform. This page covers the Linux-specific setup.

> Verified on Arch Linux (kernel 6.x, Hyprland/Wayland) against DJI Goggles N3,
> firmware `01.00.09.00`, with Python 3.12. The analog receiver installs, starts,
> tunes and restores to stock Digital O4 cleanly.

## What works on Linux today

| Feature | Status |
|---|---|
| `enable-adb`, `status`, `restore` | ✅ Works |
| Analog FPV: `analog-install`, `analog-start/stop/tune/scan/dvr`, `analog-uninstall-all` | ✅ Works (zero `/vendor` writes path verified on hardware) |
| Native `Settings > Analog` menu (`analog-install-menu`) / Persistent Root (`install-persist`) | ✅ Works. The permanent-install DUML round-trip is fixed for Linux (no adb-server cycle, which wedged the transport; a settle between back-to-back DUML calls). `/vendor` backup goes to `~/n3-backup`. |
| **Fast network** (RNDIS static IP for streaming) | ✅ Works. Finds the goggles' USB-network interface by USB ID and assigns `192.168.60.1/24` via NetworkManager (no sudo — polkit allows it). |
| **PC Display Streaming** (`stream`) | ✅ Works. Screen is captured with `wf-recorder` (wlroots/Wayland) and encoded with `h264_nvenc`; verified at 1080p60 to the goggles over `usb-adb`. |
| GUI (`python -m openn3display` with no args) | See note below |

## Prerequisites

```bash
# Arch example — adjust for your distro
sudo pacman -S --needed android-tools ffmpeg python tk wf-recorder networkmanager
```

- **`android-tools`** gives you `adb` (the app finds it on `PATH`).
- **`tk`** is only needed for the GUI.
- **`wf-recorder`** is needed only for PC screen streaming (Wayland capture). `ffmpeg` must have `h264_nvenc` (NVIDIA).
- **NetworkManager** (`nmcli`) is used to set the Fast-network static IP; without it, set the IP by hand (see Notes).
- A USB-C cable and the goggles on firmware `01.00.0900` with
  **Settings > About > OTG Wired Connection = OFF**.

### USB access (the Linux equivalent of the Windows WinUSB driver)

No Zadig, no manual driver. On a normal desktop login, `systemd-logind` grants the
active user an ACL on the goggles' USB node automatically (`uaccess`), so PyUSB can
claim the DUML bulk interface with no root and no udev rule. Confirm with:

```bash
getfacl -p "$(python - <<'PY'
import usb.core, libusb_package
d = usb.core.find(idVendor=0x2ca3, idProduct=0x0020, backend=libusb_package.get_libusb1_backend())
print(f"/dev/bus/usb/{d.bus:03d}/{d.address:03d}")
PY
)"
```

You should see a `user:<you>:rw-` line. If you are on a headless/remote login that
does not grant `uaccess`, drop a udev rule instead:

```bash
echo 'SUBSYSTEM=="usb", ATTR{idVendor}=="2ca3", ATTR{idProduct}=="0020", TAG+="uaccess", MODE="0660", GROUP="plugdev"' \
  | sudo tee /etc/udev/rules.d/99-openn3display.rules
sudo udevadm control --reload && sudo udevadm trigger
```

## Install from source

```bash
git clone https://github.com/nitinbngowda/OpenN3Display.git
cd OpenN3Display
# The OpenDJI DUML/USB helper (MIT) is not vendored; put it where the app looks for it:
git clone https://github.com/open-dji/OpenDJI.git ../OpenDJI   # or set OPENDJI_ROOT=/path/to/OpenDJI
python -m venv .venv && . .venv/bin/activate
pip install -e .
```

`find_opendji_root()` looks for `tools/root/vendor_push.py` under `./opendji`,
`../OpenDJI`, or `$OPENDJI_ROOT`.

## Standalone executable (no Python needed to run)

Each tagged release ships `OpenN3Display-Portable-Linux-x64.tar.gz` (built by the
`build-linux` job in `.github/workflows/release.yml`). Unpack it and run the binary;
it still uses the system `adb`, `ffmpeg` and `wf-recorder` from `PATH`, so install
the prerequisites above first.

```bash
tar xzf OpenN3Display-Portable-Linux-x64.tar.gz
./OpenN3Display/OpenN3Display status      # any CLI command, or no args for the GUI
```

Build it yourself with PyInstaller (needs a git checkout, for the bundled GPL source):

```bash
pip install -r requirements.txt && pip install -e .
./build_exe.sh --opendji-root ../OpenDJI   # -> dist/OpenN3Display-Portable-Linux-x64.tar.gz
```

## Use Analog FPV (headless CLI)

```bash
. .venv/bin/activate

python -m openn3display enable-adb          # session-only root ADB (resets on reboot)
python -m openn3display status              # firmware, battery, /vendor, UI state
python -m openn3display analog-install      # push the receiver bundle to /data/dji/analog (reversible)
python -m openn3display analog-start --band R --ch 5
python -m openn3display analog-tune  --band F --ch 2
python -m openn3display analog-stop         # restores stock Digital O4
python -m openn3display analog-uninstall-all
```

Everything is reversible and makes **zero `/system`/`/boot` writes**; a power-cycle
always returns the goggles to stock. See [SAFETY.md](SAFETY.md).

## GUI

`python -m openn3display` launches the Tkinter GUI. It needs `tk` installed and an
X11 or XWayland display (`$DISPLAY`). On some Wayland setups the bundled Tcl/Tk from
a standalone Python build can abort on window creation; using your distro's
system Python (built against the distro Tcl/Tk) avoids that. The headless CLI above
needs none of this.

## PC screen streaming

Stream your desktop to the goggles (1080p60). Run it **inside your Wayland session**
(`wf-recorder` needs the compositor):

```bash
# Driverless USB, no network setup needed:
python -m openn3display stream --transport usb-adb --fps 60 --bitrate 12M

# Or the Fast (RNDIS) transport — the app assigns the PC's static IP for you:
python -m openn3display stream --transport rndis-tcp --fps 60 --bitrate 12M

# Pick the monitor to capture (0 = first wlroots output, 1 = second, ...):
python -m openn3display stream --output 1
```

The DJI screen returns by itself when you stop (`Ctrl+C`) or the stream ends.

## Notes

- **Screen capture** on Linux uses `wf-recorder` (the wlroots `wlr-screencopy`
  protocol), so it works on Hyprland/Sway and other wlroots compositors. `x11grab`
  is not used (it captures black under XWayland). The encoder is `h264_nvenc`
  (NVIDIA); a non-NVIDIA box is not wired up yet.
- **Fast network:** `stream --transport rndis-tcp` (and the GUI "Set up" button)
  assign `192.168.60.1/24` to the goggles' USB-network interface via NetworkManager,
  and hand it back to DHCP afterwards. If you don't run NetworkManager, use
  `--transport usb-adb` (needs no IP) or set the address by hand
  (`ip addr add 192.168.60.1/24 dev <usb-iface>`). Analog FPV uses no network.
