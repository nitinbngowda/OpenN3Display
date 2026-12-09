# References, Citations & Upstream Licenses

OpenN3Display builds on the public research and MIT-licensed components of the open DJI FPV goggles ecosystem. No AGPL-3.0 or GPL-3.0 code is copied into this repository.

| Project / Source | License | Role & Citation in OpenN3Display |
|---|---|---|
| **OpenDJI** | MIT | Origin of the MIT-licensed `pc-display` OMX receiver (`pc_display.c`, `pc_omx.c`, `pc_omx.h`, `api.h`), two-domain atomic `/vendor` push workflow (`tools/root/vendor_push.py`), DUML v1 framing (`tools/duml/`), and N3 SELinux/root research (`findings/root-and-security/n3-root-and-persistence.md`). |
| **E420Z (`docs/PC-TO-GOGGLES.md`)** | MIT (docs) | Public documentation of the N3 TCP `5572` `[u32 LE length][Annex-B AU]` wire framing, `OMX.dji.video_decoder.avc.vc8000d → OMX.dji.iv_renderer.yuv.extra_blending` tunnel sequence, buffer allocation order before `SetupTunnel`/`Idle`, and `release` parent-UI handoff. (Reference AGPL `h264live.c` is not copied.) |
| **tinkerglass** | AGPL-3.0-or-later | Architectural reference only (no code copied) for Goggles 3 direct `/dev/dji_display` HAL rendering and FunctionFS composite USB (`tg-usbd`) discussed in `docs/RESEARCH.md` §4. |
| **OpenG3** | AGPL-3.0-or-later | Architectural reference only (no code copied) for Goggles 3 display/media pipeline comparison. |
| **toolya** | AGPL-3.0-or-later | Reference only (no code copied) for DUML v1 CRC8/CRC16 test vector verification (`550e04662a1b112740076401349d`). |
| **Khronos OpenMAX IL 1.1.2** | MIT / Khronos | Standard OpenMAX IL header definitions (`device/pc-display/include/OMX_*.h`) and `OMX_CONFIG_BOOLEANTYPE` struct layout used with DJI's `0x7f000036` (`OMX_IndexParamDisableVdecReorder`) extension index. |
| **FFmpeg & NVIDIA NVENC** | LGPL/GPL (external binary) | External user-installed `ffmpeg.exe` invoked as a subprocess (`ddagrab`, `hwupload_cuda`, `scale_cuda`, `h264_nvenc` ULL `-delay 0 -bf 0`, `vpp_qsv`, `h264_qsv`). Not statically linked or redistributed. |
| **CustomTkinter & PyInstaller** | MIT / GPL-2.0-with-bootloader-exception | Desktop dark UI framework and Windows `.exe` bundler. |
