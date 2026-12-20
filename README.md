<div align="center">

<img src="docs/images/banner.svg" alt="OpenN3Display: your PC screen and 5.8 GHz analog video on DJI Goggles N3" width="100%">

<br><br>

[![CI](https://github.com/nitinbngowda/OpenN3Display/actions/workflows/ci.yml/badge.svg)](https://github.com/nitinbngowda/OpenN3Display/actions/workflows/ci.yml)
![Goggles](https://img.shields.io/badge/goggles-DJI%20N3-2a2d32)
![Firmware](https://img.shields.io/badge/firmware-01.00.0900-f0b64a)
![Windows](https://img.shields.io/badge/Windows-10%20%7C%2011%20x64-6aa9ff)
![PC streaming latency](https://img.shields.io/badge/PC%20streaming-25--30%20ms-4cc38a)
![Analog](https://img.shields.io/badge/analog-60%20fps-4cc38a)
[![License](https://img.shields.io/badge/license-GPL--3.0--or--later-8b909a)](#license)

[![Buy me a coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/nitinbn)

**[Quick start](#quick-start)** · **[Features](#features)** · **[How it works](#how-it-works)** · **[Documentation](#documentation)** · **[Uninstall](#uninstall)** · **[Support](#support-the-project)**

</div>

---

OpenN3Display does two things with your DJI Goggles N3:

| Mode | What you get |
|---|---|
| 🖥️ **PC screen on the goggles** | Plug in USB-C, click **Start streaming** and fly your simulator in the goggles. 1080p at 60 fps, **25–30 ms** from screen to goggles. |
| 📡 **Analog FPV without a module** | The goggles' own radio receives 5.8 GHz analog video at **59.9–60.0 fps** in color. It only receives; transmitting is blocked in software. |
| 📶 **External OpenIPC video** | The **Digital** page installs an RTL8812AU/OpenIPC receiver, a selected GS key and **Settings → External OpenIPC** on the goggles. |

PC streaming changes no goggles partitions. Analog and Digital can each be installed, updated, repaired or removed from their own App page; standalone use adds a shared goggles menu and Persistent Root, managed automatically by the App.

> [!IMPORTANT]
> This works on **firmware `01.00.0900` only**. Don't update the goggles to `01.00.1000` or later: that closes the access the app needs.
> The project is unofficial and not connected to DJI. Use it at your own risk and read [Safety & Recovery](docs/SAFETY.md) first.

## Screenshots

<div align="center">
<table>
<tr>
<td width="50%"><img src="docs/images/app-stream.png" alt="The Stream page with connection, bitrate and encoder"></td>
<td width="50%"><img src="docs/images/app-analog.png" alt="The Analog page while receiving on channel R5"></td>
</tr>
<tr>
<td align="center"><b>Stream</b> your PC screen</td>
<td align="center"><b>Analog</b> with one click per channel</td>
</tr>
<tr>
<td colspan="2"><img src="docs/images/goggles-analog.png" alt="Analog on the goggles: weak signal warning, menu, channel grid and picture settings"></td>
</tr>
<tr>
<td colspan="2" align="center"><b>On the goggles:</b> signal warning, in-flight menu, channel grid and picture settings</td>
</tr>
</table>
<sub>The app is shown with sample values. The goggles screens come from the real drawing code, over a painted background.</sub>
</div>

## Features

### 🖥️ PC streaming

- **One click, or `Ctrl+Alt+S`** from inside a fullscreen simulator.
- **Two connections.** *Fast* takes 25–30 ms and needs a one-time network setup that the app does for you. *Plug and play* needs no setup and is about 10 ms slower.
- **NVIDIA, Intel and AMD.** The app finds the hardware encoder by itself. NVIDIA is the fastest; the 25–30 ms were measured with it.
- **Checks before it starts.** USB, ADB, firmware, Analog, encoder and network are checked while the DJI screen is still on. The first problem is shown with a button that fixes it.
- **Battery and temperature on the goggles**, not on your PC monitor.
- **The DJI screen comes back by itself** when you stop, close the app or lose the connection.

### 📡 Analog FPV

- **All 40 channels** (bands A, B, E, F and R), from the app or with the joystick in flight.
- **Find my channel** searches for your drone and switches to it. With one transmitter on A1, 10 of 10 searches ended on the right channel ([test](docs/ANALOG_RESEARCH.md#324-the-new-version-on-the-goggles)).
- **Two antennas.** The goggles combine both, and go back to the better one if that doesn't work. Under **Advanced > Antenna** you can choose AUTO, ANT2 or ANT3 instead.
- **Recording to the SD card** as 1080p MP4 at about 60 fps, with AVI as a fallback. Clips can be replayed on the goggles (slow motion) or copied to the PC.
- **A clear HUD:** signal bars, channel, recording time and goggles battery, plus a warning when the signal gets weak.
- **Works without a PC** once installed: open **Settings > Analog** on the goggles.

### 🛟 Install and recovery

- **Install, Update or Repair.** The app compares the goggles with its own files and offers only what is needed. Updates keep your channel, settings and recordings.
- **Undo built in.** The vendor partitions are backed up before they are changed, every file is verified, and a failed switch puts the old version back.
- **One click to remove everything** and return to stock.
- **Support report** as a ZIP from the **Logs** page, without your Windows user name.

<details>
<summary><b>Technical details of Analog</b></summary>

<br>

- **Radio:** the Sparrow2 changes are in RAM only and disappear at power-off. 10 MHz bandwidth at 15.36 MSPS; demodulation runs on the radio's own CP core at 624 MHz. 20 MHz is an experimental bench option, off by default: it still loses a few blocks per second ([§34.9](docs/ANALOG_RESEARCH.md#349-20-mhz-3072-msps-all-findings-in-one-place)).
- **Dashed lines:** a DC tracker in the radio hook removes most of them. It is on by default since 16 December 2026. To turn it off, create `/data/local/tmp/odji/no_dcfit` on the goggles. Not tested yet: PAL, a start after a power-on, and an O4 link afterwards ([§33.7](docs/ANALOG_RESEARCH.md#337-the-tracker-ships-and-is-on-by-default-2026-12-16)).
- **Decoder:** 3-line adaptive comb filter for color, NEON, 640×480 motion-adaptive deinterlacing (`ADAPTIVE`) by default: no 16.7 ms stale field on motion as with the old `WEAVE` default. The streak filter and the black-and-white line comb are on by default, and the receiver queues its next radio request early (L2), which halves the radio-to-host lag. To turn L2 off, create `/data/local/tmp/odji/no_pipe_epoch`. Measured on the goggles at 60 FPS on a strong signal; not tested yet at flight range, with PAL, or glass-to-glass ([§36](docs/ANALOG_RESEARCH.md#36-phase-1--phase-2-latency-reduction-and-picture-quality--live-goggles-ab-bench-2026-12-18)).
- **Renderer:** `n3_analog_disp` draws straight to `/dev/dji_display`. The default `HYBRID` mode needs 7.4–7.5 ms per frame in 16:9 and 9.2 ms in 4:3, of 16.7 ms available.
- **Recording:** hardware H.264 at 12 Mbit/s. It needs an SD card, keeps 256 MiB free, and a clip survives a crash with at most about 3 s lost.
- **Controls:** OK opens the menu, Back goes back, and holding Back for 1.2 s leaves Analog. The menu shows `Loading menu` until DJI's joystick is ready, about 24 s after the start.
- **While Analog runs**, `dji_gfsk_agent` and `dji.media_server` are paused and started again afterwards.

Measurements, dead ends and memory maps are in [ANALOG_RESEARCH.md](docs/ANALOG_RESEARCH.md).

</details>

## Quick start

### What you need

- DJI Goggles N3 on firmware `01.00.0900`, with **Settings > About > OTG Wired Connection** set to **OFF**
- A Windows 10 or 11 PC (x64) and a USB-C cable
- For recording: an SD card in the goggles

### Portable app (recommended)

1. Get `OpenN3Display-Portable-Windows-x64.zip` from [Releases](https://github.com/nitinbngowda/OpenN3Display/releases), or [build it](#build-the-app), and unzip it anywhere. Python, FFmpeg and ADB are not needed.
2. Switch on the goggles, plug in the USB cable and open `OpenN3Display.exe`.
3. Click **Install driver** if the app asks for it, then **Connect**.
4. **PC screen:** open **Stream** and click **Start streaming**.<br>
   **Analog:** open **Analog**, click **Install** and restart the goggles when asked. The battery must be at 40 % or more.<br>
   **Digital:** choose the GS key on **Digital**, click **Install Digital** and restart. The App installs the boot service, verifies the cold-start menu and offers **Repair** if either side is missing.

The [setup guide](docs/SETUP.md) explains every step.

### From source

```powershell
git clone https://github.com/nitinbngowda/OpenN3Display.git
cd OpenN3Display
python -m pip install -r requirements.txt
python -m pip install -e .
python -m openn3display
```

### Build the app

```powershell
# Portable folder and ZIP with everything inside
.\build_exe.ps1 -Portable

# Single .exe that uses the FFmpeg and ADB on your PC
.\build_exe.ps1
```

Both end up in `dist\`.

### Update

1. Unzip the new version and open it. Your settings are kept in `%USERPROFILE%\.openn3display`.
2. Connect the goggles. If their version is older, the **Analog** page shows **Update now**. Don't uninstall first.
3. Restart the goggles when asked. The app checks that Analog came back.

PC streaming needs no update step: its receiver is copied again at each start.

## Command line

The same functions are available as `openn3display <command>`:

| Task | Commands |
|---|---|
| Stream | `stream`, `probe-gpu`, `restore` |
| Goggles | `status`, `enable-adb`, `install-persist`, `uninstall-persist`, `persist-status` |
| Backups | `backup-vendor`, `verify-backups` |
| Install Analog | `analog-status`, `analog-update`, `analog-install`, `analog-install-menu`, `analog-remove-menu`, `analog-uninstall`, `analog-uninstall-all` |
| Use Analog | `analog-start`, `analog-stop`, `analog-tune`, `analog-scan`, `analog-dvr`, `analog-synth` |

Examples are in the [setup guide](docs/SETUP.md#4-headless-cli-usage).

## How it works

```mermaid
flowchart LR
    subgraph PC["Windows PC"]
        A["Desktop<br/>(DXGI capture)"] --> B["Color conversion<br/>(D3D11, on the GPU)"] --> C["H.264 encoder<br/>(NVENC, 1.5-2.1 ms)"]
    end
    subgraph G["DJI Goggles N3"]
        D["n3_video0_rx"] --> E["Hardware decoder<br/>(2-5 ms)"] --> F["Display plane VIDEO0<br/>+ battery overlay"]
        R["5.8 GHz radio<br/>(Sparrow2, receive only)"] --> S["s2_sdr_daemon<br/>(video decoder)"] --> T["n3_analog_disp<br/>(scaling, menu, HUD)"] --> U["Display<br/>+ MP4 recording"]
    end
    C -->|"USB, TCP port 5572"| D
```

The upper path is PC streaming, the lower one is Analog. Only one of them runs at a time.

<details>
<summary><b>How the latency went from 95 ms to 25 ms</b></summary>

<br>

Measured by filming a millisecond clock on the PC next to the goggles.

| Step | What changed | Latency |
|---|---|---|
| Start | FFmpeg with CPU scaling, stock `/vendor` receiver | 95–100 ms |
| Receiver settings only | Reordering off, smaller input buffers | 95–100 ms |
| GPU encoding | `d3d11-nvenc` without CPU scaling | 50–60 ms |
| Fewer receiver buffers | 4 instead of 7, real timestamps | 38–52 ms |
| `n3_video0_rx` | Own receiver, nothing written to `/vendor` | 40–55 ms |
| **`n3_dxgi_nvenc.exe` (default)** | **Own sender instead of FFmpeg** | **25–30 ms** |

*Plug and play* (`usb-adb`) adds about 10 ms. Intel Quick Sync through FFmpeg measured 120 ms or more, because it buffers frames internally.

The result varies by a few milliseconds because the PC monitor and the goggles refresh independently. DJI's own O4 link takes about 24–32 ms. All variants are in [RESEARCH.md](docs/RESEARCH.md).

</details>

## Uninstall

Click **Uninstall** on the **Device** page, or run `openn3display analog-uninstall-all`. Then restart the goggles. That removes the Analog menu, its files and Persistent Root. Recordings stay on the goggles.

If you only streamed your PC screen, nothing starts with the goggles. A small receiver and its log stay in `/data/local/tmp/odji` until you uninstall.

## Documentation

| For users | |
|---|---|
| [Setup guide](docs/SETUP.md) | Installing, connecting, command line, building |
| [Safety & Recovery](docs/SAFETY.md) | What is written where, backups, getting back to stock |
| [Changelog](CHANGELOG.md) | What is new and what was tested |

| For developers | |
|---|---|
| [Knowledge transfer](docs/AGENT_KT.md) | Ground rules, address map, known traps, code map |
| [Analog research](docs/ANALOG_RESEARCH.md) | Radio, decoder, recording and bench results |
| [Streaming research](docs/RESEARCH.md) | Latency measurements, display and encoder findings |
| [Hardware census](docs/HARDWARE_AND_HEADTRACKING.md) | What is inside the N3, and head tracking |
| [References](docs/REFERENCES.md) | Every project and tool this builds on |
| [Contributing](CONTRIBUTING.md) | Safety, licensing and tests |

## Support the project

If OpenN3Display is useful to you, you can buy me a coffee. Thank you!

<div align="center">

[![Buy me a coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-buymeacoffee.com%2Fnitinbn-FFDD00?style=for-the-badge&logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/nitinbn)

</div>

Bug reports help too. Please attach the report from the **Logs** page.

## Credits

OpenN3Display builds on the work of the DJI goggles research community:

- **[OpenDJI](https://github.com/open-dji/OpenDJI)** (MIT): N3 root and ADB research, the safe `/vendor` update method, the file validator and the first PC receiver.
- **AnalG3N** (GPL-3.0-or-later): the Sparrow2 receiver and the analog video decoder that ours descends from.
- **djAI** (MIT): the AVI picture decoder and the basis of the DC tracker.
- **OpenGoggles** (MIT): antenna and gain safeguards, and the NTSC color calibration.
- **analog-n3** (GPL-3.0-or-later): weak-signal lock and N3 calibration findings.
- **E420Z**: public documentation of the stream format.
- **free-visor, tinkerglass, OpenG3 and toolya**: published research. No code was copied from them.
- **[ArmasF31](https://github.com/ArmasF31/dji-goggles-n3-pc-stream)**: the idea of showing battery and temperature while streaming.

Tools: [NVIDIA Video Codec SDK](https://developer.nvidia.com/nvidia-video-codec-sdk), [Khronos OpenMAX IL](https://www.khronos.org/openmax/), [FFmpeg](https://ffmpeg.org/), [Android Platform-Tools](https://developer.android.com/tools/releases/platform-tools), [Zadig](https://github.com/pbatard/libwdi), [PyUSB](https://github.com/pyusb/pyusb), [libusb](https://libusb.info/), [PyInstaller](https://pyinstaller.org/) and the Roboto font. The full list with licenses is in [REFERENCES.md](docs/REFERENCES.md).

## License

Copyright (c) 2026 nitinbngowda. **OpenN3Display is free software under the GNU General Public License, version 3 or later** ([LICENSE](LICENSE)).

- You may use, share, change and sell it. If you pass it on, changed or not, you have to pass on the source code and these same rights too.
- Our own programs that use DJI's or NVIDIA's closed libraries come with a [linking permission](THIRD_PARTY_NOTICES.md#11-linking-permission-gpl-30-section-7) for that.
- The analog radio and decoder code descends from AnalG3N and is under the same license.
- Files from OpenDJI and djAI stay under **MIT** ([LICENSE-MIT](LICENSE-MIT)).
- It comes without any warranty.
- Earlier versions stay under the license they came with: MIT up to v0.3.4, PolyForm Strict for our own code in v0.4.0 and v0.4.1.
- Bundled tools keep their own licenses. [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) lists every file.
