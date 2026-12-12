# Third-Party Notices & Binary-to-Source Correspondence

OpenN3Display's original source code (Python host GUI/CLI in `src/openn3display/`, native DXGI→NVENC sender in `host/dxgi-nvenc-sender/`, `VIDEO0` zero-copy receiver in `device/video0-rx/`, `n3_analog_disp.c`, `mod_n3_menu.c`, `n3_lk_probe.py`, and shell launchers) is licensed under the **MIT License** (see `LICENSE`).

**Important Licensing Distinction:** While the OpenN3Display application source is MIT-licensed, the **repository's prebuilt Analog SDR binaries** (`device/prebuilt/analog/s2_*`) and the **Portable Windows ZIP (`OpenN3Display-Portable-Windows-x64.zip`)** include **GPL-3.0**, **LGPL-2.1+**, and **Apache-2.0** components invoked as separate executables/firmware hooks. Those components are **not** relicensed under MIT and remain governed by their respective upstream licenses.

## Binary-to-Source Correspondence

| Shipped Binary / Artifact | License | Source Location / Upstream |
|---|---|---|
| **`OpenN3Display.exe`** | MIT (app) + PSF / PyInstaller GPL-2.0-with-bootloader-exception | `src/openn3display/` |
| **`bin/n3_dxgi_nvenc.exe`** | MIT | `host/dxgi-nvenc-sender/n3_dxgi_nvenc.cpp` (`nvEncodeAPI.h`: MIT) |
| **`device/prebuilt/n3_video0_rx`** | MIT | `device/video0-rx/n3_video0_rx.c` |
| **`device/prebuilt/mod_pc_display_exp.so`** | MIT | `device/pc-display/` (OpenDJI MIT + Khronos OMX headers) |
| **`device/prebuilt/analog/n3_analog_disp`** | MIT | `device/analog-sdr/n3_analog_disp.c` |
| **`device/prebuilt/analog/mod_n3_menu.so`** | MIT | `device/analog-sdr/mod_n3_menu.c` |
| **`device/prebuilt/analog/die_probe`, `s2_usb3_ctl`** | MIT | https://github.com/open-dji/OpenDJI (`sdr/`) |
| **`device/prebuilt/analog/s2_sdr_daemon`, `s2_ap_hook.bin`, `s2_cp_hook_n3.bin`** | **GPL-3.0** | `device/analog-sdr/` (`s2_sdr_daemon_n3.c`, `s2_ap_hook.c`, `s2_cp_hook_n3.c`, derived from `AnalG3N` GPL-3.0 + `OpenDJI` MIT) |
| **`bin/ffmpeg.exe`** (Portable ZIP only, unmodified subprocess) | LGPL-2.1+ / GPL-3.0 (Gyan.dev full build) | https://ffmpeg.org · https://www.gyan.dev/ffmpeg/builds/ |
| **`bin/adb.exe`, `AdbWinApi.dll`, `AdbWinUsbApi.dll`** (Portable ZIP only) | Apache-2.0 | https://developer.android.com/tools/releases/platform-tools |
| **`bin/zadig-2.9.exe`** (Portable ZIP only, SHA-256 verified subprocess) | **GPL-3.0** (`pbatard/libwdi v1.5.1`) | https://github.com/pbatard/libwdi/releases/tag/v1.5.1 |
| **PyUSB & `libusb-package` / `libusb-1.0.dll`** | BSD-3-Clause / LGPL-2.1 | https://github.com/pyusb/pyusb · https://libusb.info |

For full research citations and prior-art attributions, see `docs/REFERENCES.md`.
