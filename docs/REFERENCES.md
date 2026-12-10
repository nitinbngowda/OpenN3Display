# References, Citations & Upstream Licenses

OpenN3Display builds on the public research and MIT-licensed components of the open DJI FPV goggles ecosystem. No AGPL-3.0 or GPL-3.0 code is copied into this repository.

| Project / Source | License | Role & Citation in OpenN3Display |
|---|---|---|
| **AnalG3N** | MIT | Reference for v9.1 Sparrow2 44–55 FPS dual-antenna MRC analog pipeline, O(1) active DMA-BUF surface resolution, clean backlight keep-awake (`DeviceDisplayBackLightControlMode_set_func`), and `gps.default.so` `DT_NEEDED` persistence analysis in `docs/ANALOG_RESEARCH.md`. |
| **OpenDJI** | MIT | Origin of the MIT-licensed `pc-display` OMX receiver (`pc_display.c`, `pc_omx.c`, `pc_omx.h`, `api.h`), offline ELF64/AArch64 mod validator (`mods/host/elf_validate.py`, commit `f528130`), two-domain atomic `/vendor` push workflow (`tools/root/vendor_push.py`), DUML v1 framing (`tools/duml/`), Sparrow2 SDR N3 bring-up (`sdr/`), and N3 SELinux/root research (`findings/root-and-security/n3-root-and-persistence.md`). |
| **E420Z (`docs/PC-TO-GOGGLES.md`)** | MIT (docs) | Public documentation of the N3 TCP `5572` `[u32 LE length][Annex-B AU]` wire framing, `OMX.dji.video_decoder.avc.vc8000d → OMX.dji.iv_renderer.yuv.extra_blending` tunnel sequence, buffer allocation order before `SetupTunnel`/`Idle`, and `release` parent-UI handoff. (Reference AGPL `h264live.c` is not copied.) |
| **tinkerglass** | AGPL-3.0-or-later | Architectural reference only (no code copied) for Goggles 3 direct `/dev/dji_display` HAL rendering, FunctionFS composite USB (`tg-usbd`), and the `/vendor` active-mapping `EBUSY` lesson (PR #77) discussed in `docs/RESEARCH.md` §4. |
| **free-visor (`fuck-visor`)** | GPL-3.0-or-later | Architectural reference only (no code copied) for Sparrow2 high-FPS analog FPV techniques (`L1C2` mute-lock, settle-gap stall fix, `m7pick-ov` chase-ring overlap, `fix33` despiker) documented in `docs/ANALOG_RESEARCH.md`. |
| **OpenGoggles** | MIT (host) | Architectural reference only (no code copied) for Goggles 3 `bringup_on.sh` and `sdr-canvas.bin` (`OSDR`) display IPC documented in `docs/ANALOG_RESEARCH.md`. |
| **OpenG3** | AGPL-3.0-or-later | Architectural reference only (no code copied) for Goggles 3 display/media pipeline comparison. |
| **toolya** | AGPL-3.0-or-later | Reference only (no code copied) for DUML v1 CRC8/CRC16 test vector verification (`550e04662a1b112740076401349d`). |
| **Khronos OpenMAX IL 1.1.2** | MIT / Khronos | Standard OpenMAX IL header definitions (`device/pc-display/include/OMX_*.h`) and `OMX_CONFIG_BOOLEANTYPE` struct layout used with DJI's `0x7f000036` (`OMX_IndexParamDisableVdecReorder`) extension index. |
| **ArmasF31 (`dji-goggles-n3-pc-stream`)** | Public reference | Inspiration for displaying live Goggles Battery % and SoC temperature telemetry while streaming (implemented natively on N3 hardware display plane 5 `gfx0` in `device/video0-rx/n3_video0_rx.c`). |
| **NVIDIA Video Codec SDK (`nvEncodeAPI.h`)** | MIT | Standard NVENC C API header used by our clean-room MIT native C++ sender (`host/dxgi-nvenc-sender/n3_dxgi_nvenc.cpp`). |
| **FFmpeg** | LGPL/GPL (external binary) | External `ffmpeg.exe` invoked as a subprocess for fallback hardware encoders (`d3d11-nvenc`, `qsv-zc`, `amf-d3d11`). Bundled unmodified in the Portable ZIP; not statically linked. |
| **Android Platform-Tools (`adb.exe`)** | Apache-2.0 (external binary) | Official ADB client invoked as a subprocess for device communication, status checks, and `usb-adb` port forwarding. Bundled unmodified in the Portable ZIP. |
| **Zadig 2.9 (`pbatard/libwdi v1.5.1`)** | GPL-3.0 (external binary) | Official standalone Windows USB driver installer (`zadig-2.9.exe`, SHA-256 verified) launched on demand to bind `WinUSB` to `MI_04` on fresh PCs. Bundled unmodified in the Portable ZIP; not linked. |
| **PyUSB & `libusb-package` (`libusb-1.0`)** | BSD-3-Clause / LGPL-2.1 | Pure-Python USB bulk transport used for DUML v1 session-ADB activation on `MI_04`. |
| **Python `tkinter`/`ttk` & PyInstaller** | PSF / GPL-2.0-with-bootloader-exception | Native Win32 dark desktop UI and Windows `.exe` bundler. |
