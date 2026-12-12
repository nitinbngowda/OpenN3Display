# Third-Party Notices

OpenN3Display itself is licensed under the **MIT License** (see `LICENSE`).

The prebuilt **Portable Windows ZIP (`OpenN3Display-Portable-Windows-x64.zip`)** bundles unmodified external command-line tools and installers as separate executables invoked as subprocesses. They are not linked into OpenN3Display and remain governed by their respective upstream licenses:

| Bundled Component | License | Upstream Source |
|---|---|---|
| **FFmpeg (`bin/ffmpeg.exe`)** | LGPL-2.1+ / GPL-2.0+ (depending on build flags; Gyan.dev full build is GPL-3.0) | https://ffmpeg.org / https://www.gyan.dev/ffmpeg/builds/ |
| **Android Platform-Tools (`bin/adb.exe`, `AdbWinApi.dll`, `AdbWinUsbApi.dll`)** | Apache-2.0 | https://developer.android.com/tools/releases/platform-tools |
| **Zadig 2.9 (`bin/zadig-2.9.exe`)** | GPL-3.0 (`pbatard/libwdi v1.5.1`) | https://github.com/pbatard/libwdi/releases/tag/v1.5.1 |
| **NVIDIA Video Codec SDK Header (`host/dxgi-nvenc-sender/nvEncodeAPI.h`)** | MIT | https://developer.nvidia.com/nvidia-video-codec-sdk |
| **Khronos OpenMAX IL 1.1.2 Headers (`device/pc-display/include/OMX_*.h`)** | MIT / Khronos | https://www.khronos.org/openmax/ |
| **OpenDJI portions (`device/pc-display/`, `device/api.h`, optional `opendji/`)** | MIT | https://github.com/open-dji/OpenDJI |
| **Analog SDR ecosystem binaries (`device/prebuilt/analog/s2_sdr_daemon`, `s2_ap_hook.bin`, `s2_cp_hook_n3.bin`)** | GPL-3.0 (derived from `AnalG3N` / `OpenDJI` Sparrow2 SDR research; source in `device/analog-sdr/`) | https://github.com/open-dji/OpenDJI · https://github.com/AnalG3N |
| **PyUSB & `libusb-package` / `libusb-1.0.dll`** | BSD-3-Clause / LGPL-2.1 | https://github.com/pyusb/pyusb · https://libusb.info |

For full research citations and prior-art attributions, see `docs/REFERENCES.md`.
