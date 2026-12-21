<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Running the host app on Linux

The Python app can set up and control the Analog receiver on Linux. The PC
streaming page is hidden: a Linux screen-capture and encoder backend is not
implemented yet. Everything on the goggles side is unchanged, so Analog,
recording and the native `Settings > Analog` menu work without the PC after
installation.

## Requirements

- Linux x86-64;
- Python 3.10 or newer with Tk (`python3-tk` on Debian/Ubuntu);
- `adb` and `ffmpeg` on `PATH`;
- `pyusb` and `libusb-package` (installed from `pyproject.toml`);
- an OpenDJI checkout containing `tools/root/vendor_push.py`. The app finds a
  sibling `OpenDJI` checkout automatically; elsewhere set `OPENDJI_ROOT`;
- read/write access to the goggles' USB device. A udev rule such as:

  ```udev
  SUBSYSTEM=="usb", ATTR{idVendor}=="2ca3", MODE="0666", TAG+="uaccess"
  ```

  Reload udev and reconnect the goggles after adding it. Desktop Linux usually
  provides this through distribution packages instead.

## Install and run

From the checkout:

```sh
python3 -m venv .venv
.venv/bin/pip install -e . pytest
.venv/bin/python -m openn3display
```

The window opens on **Analog** with **Analog**, **Device** and **Logs** pages.
The **Stream** page and Ctrl+Alt+S shortcut are absent on Linux. The app does
not replace itself from the GitHub Windows releases; update it from source.
Goggles backups default to `~/.openn3display/backup`.

1. Plug in the goggles, wait for their menu, and click **Connect**. On a fresh
   boot the app enables session ADB through the goggles' direct DUML blackbox
   command; no preinstalled script is required.
2. Click **Install Analog** (or **Update now** / **Repair**). This installs the
   `/data` bundle, the native menu, and Persistent Root using the same checks
   as the Windows app.
3. Restart the goggles when asked. Persistent Root brings ADB back after the
   restart, and the native menu is available at `Settings > Analog`.
4. Start Analog from the native menu, or click **Start Analog** while connected.

The main untethered workflow does not use the PC: unplug it, open
`Settings > Analog`, choose a channel and use the goggle controls. DVR
recording and the future DVR audio recorder run entirely on the goggles.
While the PC is connected the USB microphone is not available, so audio
recording is an untethered operation.

## Command line

The same operations are available without the GUI:

```sh
python3 -m openn3display analog-status
python3 -m openn3display analog-update
python3 -m openn3display analog-start --band R --ch 5
python3 -m openn3display analog-stop
python3 -m openn3display analog-dvr list
```

`stream` and `probe-gpu` refuse to run on Linux with a clear message. The
goggles-side `n3_video0_rx` receiver is already built for Android and remains
available for the future Linux capture backend.

## What is still Windows-only

- PC screen capture and H.264 encoding (DXGI/NVENC, FFmpeg QSV/AMF);
- the Stream page, encoder probing, RNDIS "Fast network" setup and the global
  Ctrl+Alt+S shortcut;
- the packaged Windows executable and its in-app self-update;
- Zadig/WinUSB driver installation. Linux uses kernel USB access and udev.

Device control and Analog/DVR work do not depend on any of those pieces.
