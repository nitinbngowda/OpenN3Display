<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Analog stack audit, 2026-12-20

Branch `audit/analog-2026-12-20`, cut from `origin/main` at `0c7eb48` (v0.6.1). Offline only. **No `adb`, `fastboot`,
`s2_usb3_ctl`, `die_probe` or other device command was run, and nothing reached the goggles.** Builds went to `build/`
(gitignored). Nothing under `device/prebuilt/` and no `device/analog-sdr/*.sh` file was changed.

Labels: **[proven-offline]** means reproduced by a test or harness that was run. **[modelled]** means a model test or
simulator. **[from-docs §x]** means the source is a bench record. **[suspected]** means the finding rests only on reading
the code: it cites exact lines but has not been executed. A finding with a reproduction or a precise citation goes in
the table; one with neither goes in §3.

## 1. TL;DR

1. **P0, proposed (S1):** `s2_rf_switch.sh` pulses gpio0 after it has seen `dji_glasses` bound (`stage_radio` → `fail_and_revert`); model test in.
2. **P0, fixed `052a65e` (D2/H1):** `w32` could store into L1C ITCM, or aim the hook's DMA arm at TXDFE via the dump-base pointer.
3. **P0, proposed (S2):** UI starts that ignore or time out on `rf-switch.lock`; reset guards see only a *bound* UI, not a starting one.
4. **P1, proposed (D1):** QUAD (default) + B/W FAST, or no CP, is refused (`0xe0000006`) and read as a 20 MHz failure: reset loop.
5. **P1, proposed (S3):** `stop --after-exit` can end the next session (§34.6 not closed). **P1 (R2):** v0.6.0 confs keep chroma smooth on.
6. **Fixed:** MP4 ring out-of-bounds copy at an exact fill (`b88eb9a`); RSSI shown up to 25 dB too weak at low gain (`b221903`).
7. **Decoder (fuzz):** stays NTSC-locked on PAL (C1), wrong parity after an interlace change (C2), false colour at 8–10 dB (C3).
8. **Latency [modelled]:** NTSC 33.9 ms (FIFO VOP) → 31.3 with `exp_disp_latest` → 29.7 with a proposed late-latch; floor 24.8.
9. Whether VOP queues FIFO is unknown offline: bench item H3 decides whether `exp_disp_latest` helps at all.
10. No device command was run. No prebuilt, `.sh` or default was changed; every fix has a test that fails on main.

## 2. Findings

Severity: P0 safety, P1 wrong behaviour users hit, P2 latent or edge case, P3 hygiene or docs. ID prefixes: R
renderer, D daemon, H hooks, S scripts/loader/host, C decoder, T tests, G docs.

| ID | Sev | Category | File:line | Evidence / reproduction | Label | Status |
|---|---|---|---|---|---|---|
| S1 | P0 | bug | `s2_rf_switch.sh:625-627` → `:489-499` → `:412-417` (`pulse_gpio0_reset` `:353`) | `test_audit_proposals.py::test_no_gpio_reset_after_ui_binds_during_setup` writes gpio0 with `ui_bound` true; passes with §8.1 | [modelled] | proposed §8.1 |
| S1b | P0 | gap | `s2_rf_switch.sh:114-126` (`on_interrupt`), every `fail_and_revert` (598-726, 960, 985) | same unguarded `do_hw_revert`; §8.1 covers all of them | [suspected] | proposed §8.1 |
| S2 | P0 | race | `n3_analog_launcher.sh:794-802` (`glasses_up_menu` ignores `rf-switch.lock`), `n3_menu_supervisor.sh:210-219` (gives up after 40 s), `:422-426` (`setprop` fallback after 5 s), launcher `:986` (`do_recover` ignores the lock timeout), `device.py:983` (`restore_stock_ui` setprop fallback) | reading; the guards (`s2_rf_switch.sh:447`, daemon `ui_bound` `:2723`, `n3_lk_load.c:147`) test only 0x1c00 | [suspected] | proposed §8.2 |
| D2 | P0 | gap | `s2_sdr_daemon_n3.c:5248-5262` (`w32`) vs `:5273` (`readmem` refuses ITCM) | `test_analog_native.py::test_debug_memory_commands_never_touch_l1c_itcm` fails on main; `sdr/test_n3_mem_guard.c` | [proven-offline] | **fixed `052a65e`** |
| H1 | P0 | gap | `s2_ap_hook.c:518-525` (`get_live_dump_base` accepts 0x50000000..0x53000000) + `:511-516` (single-address filter) | scratch `guard_model.c` (verbatim lines) shows W32 0x71201ddc ← 0x52080000 then capture writes 0x52080020..5c | [proven-offline] | daemon side fixed `052a65e`; hook proposed §8.6 |
| D1 | P1 | bug | `s2_sdr_daemon_n3.c:2415-2423` (`ant_in_use`), `:5374-5382` (flags), `:5619-5635` (0xe0000006 = "20 MHz"); hook `s2_ap_hook.c:2373` | `test_audit_proposals.py::test_quad_request_is_never_refused_at_10_mhz`: cp=0 or vmode=1 → refused; passes with §8.3 | [modelled] | proposed §8.3 |
| S3 | P1 | race | `n3_analog_launcher.sh:1199` (one check before `start_lock_wait`) | `test_audit_proposals.py::test_after_exit_stop_does_not_end_a_newer_session` prints `do_stop ran; new_session=1`; passes with §8.4 | [modelled] | proposed §8.4 |
| R2 | P1 | bug | `n3_analog_disp.c:63` (`ANALOG_CONF_VERSION 2`), `:1069-1070`, `:1136-1137` | v0.6.0 saved `chroma_smooth=1` under conf_v=2 (`7a555ee n3_menu.h:43`); v0.6.1 loads it as a choice and sends `set-chroma-smooth 1`, so the new default-off never reaches upgraders | [suspected] | proposed §8.5 (changes a saved setting) |
| D5 | P2 | bug | `s2_sdr_daemon_n3.c:3903-3909`, `sdr/n3_gain_map.h:38` | `sdr/test_n3_gain_map.c::test_display_atten` vs the steps of §34.7 | [proven-offline] [from-docs §34.7] | **fixed `b221903`** |
| R1 | P2 | bug | `n3_avc_queue.h` `avc_ring_push` (skip 0 read as "no wrap") | `test_n3_avc_writer.c` `ring_test` exact-fill case fails on main at line 178 | [proven-offline] | **fixed `b88eb9a`** |
| D3 | P2 | gap | `s2_sdr_daemon_n3.c:5615`, `:5688` (keyed on site 13) vs `:3609` (N3 sync path gives site 16) | site 13 is set only at `:3540` (async 2 KiB path); a radio drop on N3 is site 16 rc -19 | [suspected] | proposed (recovery ordering, rule 4c) |
| D4 | P2 | gap | `s2_sdr_daemon_n3.c:3477`, `:3495` set `g_spec_disabled`; only `:5790` clears it | epoch pipelining (`l2=` in `[perf]`, `:4219`) stays off for later sessions after one failed read | [suspected] | proposed: clear on `set-mode analog`; needs goggles |
| D6 | P2 | gap | USB thread: `bbdump` `:4743-4759`, `readmem` `:5278-5287`, `capture` `:5332`; decode thread: `shm_ensure_mapped` `:1408-1417` | file writes on RT threads (AGENT_KT §4); debug commands except the once-per-session SHM marker | [suspected] | proposed |
| D7 | P2 | bug | `s2_sdr_daemon_n3.c:4992`, `:5158`, `:5547`, `:5665` ignore tune -3; `:5037-5041`, `:5073-5077` skip escalation | state × event table in §2.1 | [suspected] | proposed (radio ordering) |
| H2 | P2 | bug | `s2_ap_hook.c:2020` `run_iq_stream_i8` `take == 0` spin, no yield | scratch `i8_model.c` (verbatim) never exits at total = 4194310 | [proven-offline] | proposed §8.7; no shipped caller |
| H3 | P2 | bug | `s2_ap_hook.c:3208` `run_iq_stream_raw` mode B `chunk == 0` spin | scratch `raw_model.c` (verbatim), total = 4194308 | [proven-offline] | proposed §8.7; no shipped caller |
| H4 | P2 | bug | `s2_ap_hook.c:2725` `run_iq_field_fm` non-CP path, same spin | modelled from a 4-mod-8 snap fill | [modelled] | proposed §8.7; reachable only without the CP |
| H5 | P2 | bug | `s2_ap_hook.c:2417`, `:2439`: QUAD cold seed of 256 samples gives 8 probes, `s2_dcf.h:245` returns at `n <= DCF_MINC` | scratch `qseed.c`: n=256 → dc=0, ma=0; n=512 → fitted | [proven-offline] | proposed (hook ITCM: 7 B free) |
| H6 | P2 | bug | `s2_ap_hook.c:2437`: `dup2 = 1` only inside the seed branch | reading | [suspected] | proposed |
| R3 | P2 | gap | `n3_analog_disp.c` main loop: `fprintf(stderr)`, `analog.cmd` appends and `save_analog_conf` (`:948`) on the FIFO display thread | reading | [suspected] | proposed |
| R4 | P2 | gap | `n3_analog_disp.c:685-698` `next_surface` `_exit(1)` after 250 × 1 ms | a 250 ms recycle stall ends the session (safe restore, but the pilot drops to O4) | [suspected] | needs goggles (`recyc_us` max) |
| R5 | P2 | bug | `n3_dvr.h:493`, `n3_guard.h:221`, `:312`: lease ages from `time(NULL)` (wall clock) | a clock step (NTP, GPS time) reads as an expired or future lease | [suspected] | proposed: `CLOCK_MONOTONIC` or `CLOCK_BOOTTIME` |
| S4 | P1 | gap | `n3_analog_launcher.sh:1082` | in `su`, a cold-boot menu session is invisible (EPERM, comm `odji_n3_analog_`, hidepid) [from-docs §31.2] | [suspected] | proposed §8.2 |
| S5 | P2 | race | `bundle.py:73-74` boot hook removes live `rf-switch.lock`/`start.lock` at persist+10 s | the locks are boot-tagged already (`lockdir_stale`) | [suspected] | proposed |
| S6 | P2 | race | `s2_rf_switch.sh:207-209`, launcher `:858-860`, `:886-888`: stale-lock takeover `rm -rf` then `mkdir` | two takers can both hold the lock | [suspected] | proposed: `flock` on a separate file |
| S7 | P2 | gap | `analog.py:546-646` | no stock-mod MD5 check, required by CLAUDE.md §2.4 and SAFETY.md | [suspected] | proposed |
| S8 | P2 | bug | `n3_analog_launcher.sh:493` prints `ERROR:`, which `analog.py:1126` reads as a failed start | the session runs while the app reports it off | [suspected] | proposed: `WARN:` |
| C1 | P2 | bug | `sdr/cvbs/cvbs.c:341` (`V_MISS 8`), `:375` (locked V match resets `v_miss`), `cvbs_sync.c:94` (`crystal_period` clamps to the locked standard), `cvbs.c:508-509` (coast test) | fuzz seeds 104247 and 104192 of 3,500: locked to NTSC on a clean PAL tail for 42 fields (0.84 s), `hsync_on_time` 2–4 %, `CVBS_E_LOST` never fires; 6 NTSC fields ≈ 5 PAL fields, so a PAL V-sync lands in the window every 6th field | [proven-offline] (scratch fuzz harness) | proposed: drop lock when `hsync_on_time` stays low for N fields; regression = replay of the seed |
| C2 | P2 | bug | `sdr/cvbs/cvbs.c:369`, `:372` | interlaced ↔ progressive switch: 12–15 of 24–30 fields one half-line off, never relearned (parity mismatch and match alternate, `v_miss` 1/0) | [proven-offline] (scratch `cadence.c`) | proposed: count parity misses in a window |
| C3 | P2 | bug | `sdr/cvbs/cvbs_line.c:452-459` (colour killer per line, no dwell) | B/W camera, interferer at fsc, amplitude 0.06–0.10, CNR 8–10 dB: colour turns on in 4–6 of 6 runs (PAL seed 3816: 258 of 288 rows tinted, mean 35 codes); `test_cvbs_weak` checks only amplitude 0.13 | [proven-offline] (scratch `killer.c`, 1,200 runs) | proposed: field-level vote or turn-on dwell |
| C4 | P3 | bug | `sdr/cvbs/cvbs_line.c:259-260` (`nin` clamped to `LRAW`) | above 18.5 MS/s the interpolator reads up to 716 samples past `nin` (inside the struct, invisible to ASan); daemon uses 7.68/10.24/15.36 MS/s | [proven-offline] (instrumented copy) | proposed: validate `fs` in `apply_cfg` |
| C5 | P3 | bug | `sdr/cvbs/cvbs.c:418` | `need` does not advance for `fs < 63`: the caller spins (1,000 of 1,000 steps) | [proven-offline] | proposed with C4 |
| T2 | P2 | test-gap | `cvbs_yuv.c` fp16 render (`render_f16`, `render_yuv_f16`, `load_px_f16`; on by default) | no test; x86 `_Float16` model of the scalar tails vs f32: clean max 2 codes, 10 dB max 44–49 (decision flips) | [modelled] | proposed: tolerance test; golden hashes are x86 f32, so they do not cover the shipped fp16 path |
| T3 | P3 | test-gap | `cvbs_yuv.c:104-146` NEON grain body; `filter_phase` `phasor_fir`, `phase_delta`, NEON interpolation order, `repair_phase` NEON skip | `test_cvbs.c:1368` compares scalar with scalar on x86; shim run of the grain body: 200k rows, 0 differ | [proven-offline] (scratch `neon_grain.c`) | proposed: add the shim test |
| D8 | P3 | doc-drift | `s2_sdr_daemon_n3.c:3331` vs code | `bb_arrival_us` returns the oldest entry, not 0, for an old position (scratch `t_audit.c` T2) | [proven-offline] | proposed |
| D9 | P3 | bug | `s2_sdr_daemon_n3.c:2804-2806`, `:5068` vs `:4109` | fine tune dropped in Band 1, but `carrier_khz` still adds it (T3) | [proven-offline] | proposed |
| D10 | P3 | bug | `s2_sdr_daemon_n3.c:1046` | neighbour for nf 0x0887 is 0x0888, refused by `is_valid_n3_5g_nf` (T4) | [proven-offline] | proposed (tune ordering) |
| D11 | P3 | hygiene | `:1608-1625` band order vs `BAND_NAMES` `:472-474`; `write_file_atomic` `:1125-1130` leaves `.tmp`; `shm_share_start` `:1348-1359` stale fds | reading | [suspected] | proposed |
| H8 | P3 | bug | `sdr/s2_rate.h:28` `(r << 12)` overflow above 2^28 cycles | scratch `rate_model3.c`: max 0.8 % error at 2× rate | [proven-offline] | proposed |
| H9 | P3 | bug | `s2_ap_hook.c:~2160` left shift of a negative `int8_t` | C11 §6.5.7 | [suspected] | proposed (`* 16`) |
| S9 | P3 | bug | `n3_lk_probe.py:173`, `:189-194` | rejects the real unaligned idle loop 0x70003bc6 and writes keys no consumer reads (scratch `probe_check.py`) | [proven-offline] | proposed |
| S10 | P3 | gap | `n3_lk_load.h:683`, `:481`; `s2_rf_switch.sh:536` (fail-open on empty `fw_ver`) | reading | [suspected] | proposed |
| S11 | P3 | hygiene | `s2_sdr_daemon_n3.c:217` dead `/vendor/odji/s2_rf_switch.sh` preference; launcher `:1275-1289` hard-coded `s2_usb3_ctl` path | reading | [suspected] | proposed |
| T1 | P3 | test-gap | `sdr_shm3.h`, `n3_shm.h`, `analg3n_version.h`, `sdr_gain.h` (golden only) | no direct C test | [proven-offline] | `sdr_command_reader.h` covered by `7eade1f` |
| G1 | P3 | doc-drift | ANALOG_RESEARCH §37.6, §37.5 | AP 24,569 B (not 24,557), .bss end 0x611f9e60, CP 6,908 B; `dma_cfg` 0x00103100; QUAD 16 B per sample at bytes 8..15 | [proven-offline] (ELF sizes, `nm`) | text in §9 |
| G2 | P3 | doc-drift | AGENT_KT §4 "QuadFusion: do not build" | QUAD4R ships as the default | [from-docs] | text in §9 |

### 2.1 Daemon recovery, state × event (contradictory cells)

| Event | Streaming | Recovering |
|---|---|---|
| `0xe0000006` at 10 MHz (QUAD refused) | read as "20 MHz not decodable": `g_bw5_refused=1`, reset (D1) | same request again after the reset |
| site 16 rc -19 (radio gone, N3 path) | generic branch: `dead_streak++`, two wasted fast probes, no DUAL/QUAD latch (D3) | — |
| tune -3 (L1C stopped) | `set-mode analog` escalates; `set-antenna`/`set-finetune` only close; `search`/`set-nf`/dup/site-5 re-arm ignore it (D7) | escalates |
| reset refused because the UI is bound | — | `dead_streak`/`site5_reclock` already cleared (`:5734-5736`), so the next tick retunes a stopped L1C (suspected, §3) |

## 3. Suspected issues (no reproduction, no exact proof)

| ID | What | What would confirm it |
|---|---|---|
| X1 | Pause handshake: `bb_pause_worker` (`:3414-3425`) can see a stale `g_bb_paused=1` after a resume and gives up after 400 ms; the worker may then render after `shm_close_digital` set `g_shm=NULL` (`:1437`) | a two-thread host model of both loops, or TSAN |
| X2 | `aux_worker_main` and `shm_share_main` inherit core 0 from the USB thread (`:4681`, spawns `:4708`/`:4717`) | `Cpus_allowed_list` in `/proc/<pid>/task/*/status`; `log_drops` in `[mem]` |
| X3 | `g_tune_quad4r` set before the tune is confirmed (`:1054`); a -2 result leaves the 4R word set with the hold released | `readmem 7124fff4 4` after a -2 tune |
| X4 | `bulk_read_exact` `if (n == 0) continue;` (`:717`) has no ZLP limit on a FIFO-45 thread | host harness whose `bulk_xfer` returns 0 |
| X5 | `CMD_W32_BATCH` (`s2_ap_hook.c:3456-3469`) does not check the rx length against the pair count | host model with a short batch |
| X6 | A timed-out CP job may still run while the AP rewrites the control page (`s2_cp_hook_n3.c:686-760`) | CP-side `req_seq` check, `done_seq` lag on the bench |
| X7 | CP MPU R11 (`s2_cp_hook_n3.c:250-264`) caches 0x731d8000..0x731fffff WT during jobs; nothing of ours lives there on N3 | list CP ISR reads in that range |
| X8 | `n3_path_align.h`: a move on one antenna can lose the restore of the first (`pa->ant` reset) | a case in `sdr/test_n3_path_align.c` |
| X9 | Menu shows defaults while a bench flag file overrides them (R F9); same-inode marker keeps stale ashmem (R F11); `shm_receive_fd` can block 1 s (R F12) | renderer bench log with each flag |
| X10 | `_menu_transaction` has no once-guard; a duplicated `run_in_dji_services` could destroy the backup of our own files | log `$$` and time at the top of the commit script over several installs |
| X11 | `stop` worst case is about 140 s against the host's 150 s timeout; a SIGHUP mid-revert leaves `dji.sdrs_agent_service=0` | kill an `adb shell` running a `trap … HUP` script |
| X13 | Decoder: garbage `cfg.std` (3..1000) never acquires; `median_f(tmp, 0)` reads uninitialised data for `fs` below ~0.36 MHz; ADAPTIVE deinterlace treats Y=0 as "not rendered"; `acq_smooth`/`cvbs_acquire` use static buffers (not reentrant: a second decoder would break); about 10 fields of ±1-code chroma after colour turns off | fuzz seed with `std=7`; sub-black test frame with ADAPTIVE across a restart; dump chroma TNR state |
| X12 | `wait_glasses_stopped` treats unbound as exited while the LD_PRELOAD instance may still be tearing down | `ps` from `dji_services`, process exit vs socket close |

## 4. Latency (brief §4, L1 to L6)

### 4.1 L1, measurement: already on main

`lat_us=` (push minus slot `ts_us`, p50/p95/max) and `recyc_min_us=` are on the renderer's 2 s `shm3:` line
(`n3_analog_disp.c:603-660`, stats in `n3_lat_stats.h`, host test `test_n3_lat_stats.c`). The daemon stamps `ts_us`
and `frame_ts_us` with `n3_lat_capture_us`. All of this landed in the overnight run of 2026-12-20 (ANALOG_RESEARCH §37),
so the brief's L1 premise ("the renderer never reads them") is out of date. Nothing was added here.

### 4.2 L2, budget (NTSC, 59.94 Hz fields, 60.00 Hz panel)

Simulator: `tools/audit/latency_model.py` (independent of `tools/overnight/sim_display_latency.py`; the two agree to
within 0.7 ms). Tests: `tests/test_audit_latency_model.py`. 60 s × 6 seeds, mean ms. Antenna to photon; camera exposure
is not included.

| Stage | Today (FIFO, FIELD) | Structural or removable | Lever |
|---|---|---|---|
| Field capture (first line to last line) | 7.75 (mean age of a line at field end) | structural | — |
| Hook ring + `m7lag_us` + 16 KiB reads | 1.16 | partly (epoch pipelining; D4 keeps it off after one failure) | D4 |
| Strip wait + decode tail | 2.85 | mostly structural (`cvbs_need` lookahead, `dec_us`) | 6/8 strips rejected on goggles (§36.4) |
| Post-commit render | 1.28 | partly | late-latch (§4.4) |
| VOP queue (frame behind a frame) | 12.30 | removable **if** VOP is FIFO | `exp_disp_latest` |
| Panel wait to the frame's line + scanout | 8.60 | the wait partly, the scan no | — |
| **Total** | **33.94** | | floor 24.79 |

### 4.3 L3, display queue depth

`libduml_hal.so` (local copy in `build/n3inspect/`): `duss_hal_display_wait_sync_signal` (0x64990) →
`ioctl_disp_vop_get_vsync` = ioctl 0xc4204415. It returns a status but no timestamp. Also exported are
`display_register_vsync_callback`, `display_register_frame_cycle_callback`, `display_timing_detail_get`,
`peek_displaying_frame` and `pop_frame`. Nothing offline shows whether VOP replaces a pending frame or queues it, so
both models are carried.

| Case | FIELD | DISP_LATEST | LATE_LATCH | LL + DL | STRIP | Floor |
|---|---|---|---|---|---|---|
| NTSC, VOP FIFO | 33.94 | 31.34 | 32.27 | 29.73 | — | 24.79 |
| NTSC, VOP latest-wins | 30.55 | 31.34 | 28.87 | 29.73 | 23.02 (68.7 % of frames tear) | 24.79 |
| PAL, VOP FIFO | 33.91 | 33.91 (no gain) | 32.37 | — | — | 28.12 |
| PAL, latest-wins | — | — | — | — | 25.54 | — |

- PAL repeats 16.7 % of refreshes (50 → 60 cadence), so there is no queue to drop and DISP_LATEST does nothing.
- `exp_disp_latest` (flag file `/data/local/tmp/odji/exp_disp_latest`, read at start and every 2 s; prototype from
  §37, off by default) shows only frames main would show: it drops stale ones and never alters pixels. Checked here:
  no double drops, output identical (`test_n3_lat_stats.c`, golden `disp_policy` sweep).
- **Measurement trap [modelled]:** with `exp_disp_latest` on, `recyc_min_us` reads like FIFO even under latest-wins.
  Measure `recyc_min_us` with the flag **off** to decide the VOP model (H3).

### 4.4 L4, present earlier

- **Late-latch** (push once the last strip's rows are staged, before the commit bookkeeping): −1.67 ms FIFO, −1.68 ms
  latest-wins [modelled]. **Proposal, not committed:** the post-commit tail draws the HUD and overlay rows from the
  commit's metadata, so an earlier push can show different HUD pixels than main. It also needs the daemon to stage
  differently. A byte-identical version must stage the HUD from the previous commit's values, which changes HUD
  timing by one field; that is a visible behaviour change for the owner to decide.
- **Per-strip present** (`SHM3_PRESENT_STRIP`): lowest mean (23.0 ms) but 68.7 % of frames tear on a 60 Hz panel without
  a scanout position [modelled]. Dead end (§7).
- No offline interface gives the scanout line, so beam racing is not possible. No panel mode-sets (AGENT_KT §4).

### 4.5 L5, pipeline items

| Item | Finding | Status |
|---|---|---|
| DC tracker lag (§27.9: `m7lag` 0.79 → 1.83 ms) | smaller jobs change the fit segmentation and therefore `dcf` output; the golden `dcf.update`/`dcf.update2` hashes would move | proposal; needs an AP cycle model |
| Thread mask `7u` shares core 0 with the USB thread | §36.4 / AR line 309 chose 7u on purpose; X2 adds that aux threads also sit on core 0 | needs goggles (`rt_budget` with mask 6u) |
| `FIELD_LATE_US 2500`, wake target | no change: the late rule decides which frames are shown, so changing it changes output | dead end for byte-identity |
| Epoch pipelining stuck off (D4) | `m7lag_us` 250–1000 µs with pipelining vs 1250–2000 µs without (brief §4 table; daemon read) | proposal; needs goggles |

### 4.6 L6, totals and flags

| Setting | NTSC FIFO | NTSC latest-wins | Flag |
|---|---|---|---|
| main | 33.9 | 30.6 | — |
| `exp_disp_latest` | 31.3 (−2.6) | 31.3 (+0.8: do not enable if latest-wins) | `/data/local/tmp/odji/exp_disp_latest` |
| + late-latch (proposal) | 29.7 (−4.2) | 29.7 | none yet |
| floor (capture + scanout) | 24.8 | 24.8 | physics |

Camera to eye adds the camera's exposure and its CVBS output delay. The realistic NTSC floor is about 25 ms plus the
camera. The glass-to-glass procedure is H4 in §10.

## 5. Optimisations

None was committed: every candidate either needs goggles to show a saving or touches hook ITCM. Proofs that do not need
goggles are listed so they can be run before any commit.

| ID | Area | Current cost | Saving | How measured | Equivalence proof | Risk | Status |
|---|---|---|---|---|---|---|---|
| O1 | AP hook `s2_ap_hook.c:2326` ternary with equal arms | 0 B (compiler folds it) | readability only | rebuild | AP sha256 unchanged (645e4d97…) [proven-offline] | none | proposed (cleanup) |
| O2 | Unused `CP_IDLE_*`/`CP_HOOK_LOAD_*` in `s2_cp_offload.h` (G3 values) | 0 B | readability | — | rebuild both hooks, compare sha256 | none | proposed |
| O3 | Daemon overlay clear 640×16 every field (`:2009-2016`, `:1514`) | per field memset | ~10 KB writes per field | [suspected] | memcmp `ovl` after each commit in a replay | low | proposed |
| O4 | Daemon `log_write` `gettid` + `aux_kick` FUTEX_WAKE per line (`:310-331`) | 2 syscalls per log line | syscalls | [suspected] | byte-identical log text | low | proposed |
| O5 | `analog.cmd` open + 2 lseek + read + close every epoch on the FIFO-45 thread (`:4764-4767`) | 5 syscalls per epoch | ~5 syscalls | [suspected] | `test_sdr_command_reader.c` (`7eade1f`) with append, truncate and replace | low | proposed; the test it needs is in |
| O6 | `now_us()` raw syscall 6–9 times per decode iteration (`:286-291`) | syscalls | vDSO | [suspected] | only telemetry moves unless `late` flips: golden decoder hashes | medium | proposed |
| O7 | Renderer: stage overlay rows only where drawn; skip the strip alpha scan when `ovl_gen` is unchanged | per frame | part of the 1.1–1.4 ms tail | [suspected] | golden `overlay` and `scale` sweeps | low | proposed; note `ovl_gen` is never bumped (G3) |
| O8 | Renderer: futex wake instead of `usleep(1000)` polling in `next_surface` | ≤1 ms per wait | ≤1 ms | [suspected] | frames unchanged | medium (HAL recycle callback needed) | needs goggles |
| O10 | Decoder despiker: precompute `s−u`, `s−w` once per line (`cvbs_line.c`) | 30–50 of ~290 ms per signal second (x86) | ~7 ms/s: NTSC −2.4 %, PAL −1.5 % (x86, 3 runs) | [proven-offline] host only | all golden decoder hashes and `test_cvbs_quality hash` identical on x86 | aarch64 `-ffp-contract` may fuse the original expression differently | proposed: needs an aarch64 hash run, or `-ffp-contract=off` for that file |
| O11 | Decoder `kw` 5-wide max per pixel → sliding max; `comb_` recomputes `du/dw` on the 16-of-80 overlap | not measured | — | [suspected] | integer/max ops are order-free: golden hashes | low | proposed |
| O9 | Scripts start/stop sleeps (`stop_daemons` `set-mode digital` + 0.3 s, supervisor `sleep 0.6`, 4 × `sleep 1` health) | 12–21 s stops (§22.7) | ~5 s per unguarded stop, 1–2 s to guarded UI | [from-docs §22.4, §22.7] | n/a (timing) | medium | proposed (`.sh` frozen) |

## 6. Coverage

| Area | Read end to end | Skimmed | Not reached |
|---|---|---|---|
| Hooks | `s2_cp_hook_n3.c`, both `.ld`, `s2_ring_snap.h`, `s2_bw5_v2.h`, `s2_cp_offload.h`, `s2_dcf.h`, `s2_rate.h`, `n3_path_align.h`, `n3_scan_slot.h`, `n3_gain_map.h`, `n3_fast_gain.h`, `build_hooks.ps1`; `s2_ap_hook.c` 1-1420, 1580-3669 | `m7_fm_dual_coh_decim2_asm` (1420-1580), `atan2_6x6_itcm.h` | G3 `stream_raw` 2977-3026 |
| Daemon | `s2_sdr_daemon_n3.c` 1-1131, 1211-1528, 1661-2020, 2141-2940, 2942-4269, 4276-4380, 4482-5812; headers `video_lock`, `sdr_gain`, `n3_agc_step`, `n3_freeze`, `n3_rt_budget`, `n3_log_ring`, `sdr_shm3`, `sdr_command_reader`, `n3_scan_slot`, `n3_gain_map`, `n3_lat_capture_us` | FFT/LUTs, font, `render_canvas`, `dvr_compose_canvas` pixel math | `dvr_mjpeg.h` internals |
| Renderer | `n3_analog_disp.c` 455-700 (prestage, finish, NBUFS, recycle), conf load/save, menu actions; `n3_avc_queue.h`, `n3_lat_stats.h`, `n3_disp_policy.h` | `mod_n3_menu.c` | — |
| Decoder | `cvbs.h`, `cvbs_std.h`, `channel.h`, `cvbs_math.h`, `cvbs_int.h`, `cvbs.c`, `cvbs_sync.c`, `cvbs_line.c`, `cvbs_render.inc`, `cvbs_field.c`, `cvbs_yuv.c`, `cvbs_yuv_neon.h`, `test_cvbs_weak.c` | `test_cvbs.c` (1-60, 120-452, 576-1019, 1347-1458), `test_cvbs_quality.c`, `test_neon_shim.h` | — |
| Scripts/host | `s2_rf_switch.sh`, `n3_analog_launcher.sh`, `n3_menu_supervisor.sh`, `n3_lk_load.c/.h`, `n3_lk_probe.py`, `bundle.py`, `analog.py` 1-1220 | `elf_validate.py`, `mod_manager.py`, `install.py`, `diagnostics.py`, `app.py` 905-995 | `analog.py` DVR part, OpenDJI `vendor_push` |

## 7. Dead ends

| Idea | Why rejected |
|---|---|
| Per-strip present (`SHM3_PRESENT_STRIP`) | 23.0 ms mean but 68.7 % of frames tear [modelled]; no scanout position available offline |
| `exp_disp_latest` for PAL | 50 → 60 cadence leaves no queued frame to drop: 0.00 ms gain [modelled] |
| `exp_disp_latest` under latest-wins VOP | +0.8 ms worse [modelled]: decide the VOP model first (H3) |
| Late-latch as a byte-identical commit | HUD rows come from the commit's metadata; earlier push shows different HUD pixels |
| Changing `FIELD_LATE_US` or the wake target | changes which frames are shown, so not byte-identical |
| 6/8 strips per field, 8 KiB reads, `SCHED_FIFO` DVR, removing `shadd16` | already rejected on goggles (AGENT_KT §4, §36.4); not retried |
| Decoder chunk width 128 | hashes identical but no speed gain (434 vs 414 ms/s, x86) and `test_sharpen_unit` hard-codes 64 |
| Sharing `N(s)` between `fu` and `fd` in the despiker | changes the float summation order: not byte-identical |
| QUAD cold seed as a code-size win (O3 of the hooks pass) | replacing the no-op 256-sample probe saves bytes, but fixing H5 is the better use of the ITCM |

## 8. Proposed patches

Not applied: `.sh` files must equal `device/prebuilt/analog/` byte for byte, and radio ordering, defaults and hook ITCM
are out of scope for an offline commit. Each has a test plan; §8.1, §8.3 and §8.4 have model tests that already pass
with the patch applied (checked by applying each patch to the working tree, running the model test, and restoring).

### 8.1 S1: no gpio0 reset under a bound UI (`s2_rf_switch.sh`)

```diff
--- a/device/analog-sdr/s2_rf_switch.sh
+++ b/device/analog-sdr/s2_rf_switch.sh
@@ pulse_gpio0_reset() {
 pulse_gpio0_reset() {
+    # Last check before the radio leaves the bus; every reset path goes through here (CLAUDE.md 2.6).
+    if refuse_if_ui_bound gpio0-reset; then
+        return 3
+    fi
     if [ ! -e /sys/class/gpio/gpio0/value ]; then
```

`refuse_if_ui_bound` is defined later in the file but called at run time, so the order is fine. After a refused reset
the radio stays in LK until reboot (no digital link); §22.2 already chose that outcome. The callers already treat a
failed pulse as non-fatal (`|| true`) and restart the agent. Test plan: remove the xfail from
`test_no_gpio_reset_after_ui_binds_during_setup`; bench H6 (read-only log check).

### 8.2 S2/S4: a starting UI counts as bound; no UI start while a radio switch runs

```diff
--- a/device/analog-sdr/s2_rf_switch.sh
+++ b/device/analog-sdr/s2_rf_switch.sh
@@ ui_bound() {
-    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != 0 ]
+    [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" != 0 ] && return 0
+    case "$(getprop init.svc.dji_glasses 2>/dev/null)" in running|restarting) return 0 ;; esac
+    return 1
 }
--- a/device/analog-sdr/n3_analog_launcher.sh
+++ b/device/analog-sdr/n3_analog_launcher.sh
@@ glasses_up_menu (start_dji_system branch)
-                if [ "$(grep -c 0x1c00 /proc/net/unix)" = 0 ]; then
+                if [ "$(grep -c 0x1c00 /proc/net/unix)" = 0 ] && wait_rf_switch_lock; then
@@ wait_glasses_stopped() {
 wait_glasses_stopped() {
+    rm -f "$RUN_DIR/glasses_start"   # a pending UI request must not undo this stop
@@ do_recover
-    wait_rf_switch_lock
+    if ! wait_rf_switch_lock; then
+        echo "WARN: a radio switch is still running; DJI UI left stopped" >&2
+        gfsk_restore || true
+        flock -u 9
+        return 1
+    fi
@@ start)
-        if disp_running || daemon_running || pgrep -x n3_avc >/dev/null 2>&1; then
+        if disp_running || daemon_running || pgrep -x n3_avc >/dev/null 2>&1 ||
+           { [ "$cmd" != start-menu ] && [ "$cmd" != synth-menu ] && menu_session_live; }; then
--- a/device/analog-sdr/n3_menu_supervisor.sh
+++ b/device/analog-sdr/n3_menu_supervisor.sh
@@ wait_radio_reset
-    while [ "$i" -lt 200 ] && [ -d "$RUN_DIR/rf-switch.lock" ] &&
+    while [ -d "$RUN_DIR/rf-switch.lock" ] &&
           [ "$(cat "$RUN_DIR/rf-switch.lock/boot_id" 2>/dev/null)" = "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)" ]; do
+        [ "$i" -lt 600 ] || { log "Radio switch still running after 120 s; not starting dji_glasses"; return 1; }
@@ 5 s fallback
                 if [ "$(grep -c 0x1c00 /proc/net/unix 2>/dev/null)" = "0" ]; then
+                    if [ -d "$RUN_DIR/rf-switch.lock" ]; then log "Radio switch running; helper starts the UI after it"
+                    else
                     log "Warning: menu helper did not restore 0x1c00 in 5s — falling back to stock UI"
                     rm -f "$RUN_DIR/menu_helper.pid" "$CMD_START"
                     setprop dji.glasses_service 1
+                    fi
```

Host side (`device.py` `restore_stock_ui`): before the `setprop dji.glasses_service 1` fallback, read
`/data/local/tmp/odji/rf-switch.lock/boot_id` and compare it with `/proc/sys/kernel/random/boot_id`. If they match,
return False ("radio reset still running"). `menu_session_live` is a new helper with the same boot-id test on
`$MENU_SESSION`. Test plan: shell model of `glasses_up_menu` with `CUR_CTX=start_dji_system` and a live
`rf-switch.lock/` (expect no launch); the existing `test_guard_requires_matching_ack_and_releases` must stay green;
bench H6.

### 8.3 D1: QUAD only where the hook streams it (`s2_sdr_daemon_n3.c`)

```diff
@@ static u32 ant_in_use(u32 ant)
     if (ant == ANT_QUAD) {
         if (g_dual_fallback || g_rf_bw == 5u) return 0u;
-        if (!(g_hook_caps & ODJI_CAP_QUAD)) return ANT_DUAL;
+        /* The hook streams QUAD only through the CP at full rate: 0xe0000006 for B/W FAST or without the CP */
+        if (!(g_hook_caps & ODJI_CAP_QUAD) || g_video_mode == 1 || !__atomic_load_n(&g_cp_ready, __ATOMIC_ACQUIRE))
+            return ANT_DUAL;
         return ANT_QUAD;
     }
@@ (stream error handling, :5619)
-                    if (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000006u) {
+                    if (g_stream_err_site == 5u && (u32)g_stream_err_rc == 0xe0000006u && g_rf_bw == 5u) {
```

With the second hunk, a 10 MHz refusal takes the generic recovery path instead of setting `g_bw5_refused` for the
life of the daemon. `quad4r_wanted()` keeps the 4R latch, so leaving QUAD for DUAL does not tear down 4R (§37.6). Test
plan: remove the xfail from `test_quad_request_is_never_refused_at_10_mhz` (with the first hunk the model passes and
the daemon passes an aarch64 syntax check, both run); bench H5.

### 8.4 S3: `stop --after-exit` decides under the lock (`n3_analog_launcher.sh`)

```diff
@@ start) and start-menu), after the rm -f of sdr-shm.bin
+        echo "$$" > "$RUN_DIR/session.gen"
@@ the renderer wrapper
-            ... /system/bin/sh "$6" stop --after-exit >/dev/null 2>&1' _ ... "$DISP_PID" \
+            ... /system/bin/sh "$6" stop --after-exit "$8" >/dev/null 2>&1' _ ... "$DISP_PID" "$$" \
@@ stop)
-        elif [ "${1:-}" = --after-exit ] && [ -d "$START_LOCK" ] && [ ! -e "$START_LOCK/stop" ]; then
-            # Clean-up after our own renderer, and a new start is already doing it.
-            echo "ANALOG_RESTARTED"
         else
             trap 'start_lock_release' EXIT
             start_lock_wait stop || echo "WARN: another start or stop is still running; recovering anyway" >&2
-            do_stop
+            if [ "${1:-}" = --after-exit ] && [ -n "${2:-}" ] &&
+               [ "$(cat "$RUN_DIR/session.gen" 2>/dev/null)" != "$2" ]; then
+                echo "ANALOG_RESTARTED"   # a newer start owns radio and UI (34.6)
+            else
+                do_stop
+            fi
         fi
```

Test plan: remove the xfail from `test_after_exit_stop_does_not_end_a_newer_session`; bench: stop from the PC, start
again within 2 s, and the new session must keep running for 60 s.

### 8.5 R2: chroma smooth default reaches v0.6.0 confs (`n3_analog_disp.c`)

```diff
-#define ANALOG_CONF_VERSION 2
+#define ANALOG_CONF_VERSION 3   /* 3: chroma_smooth is a choice (v0.6.0 saved its old default, 1, under conf_v=2) */
@@ load
-    int conf_v = 0, saved_preset = -1, saved_rf_bw = 0;
+    int conf_v = 0, saved_preset = -1, saved_rf_bw = 0, saved_chroma = -1;
@@
         } else if (strcmp(k, "chroma_smooth") == 0) {
-            ic->chroma_smooth = atoi(v) ? 1 : 0;
+            saved_chroma = atoi(v) ? 1 : 0;
@@
-    if (saved_preset >= 0 && conf_v >= ANALOG_CONF_VERSION) ic->preset = saved_preset;
-    if (conf_v >= ANALOG_CONF_VERSION && (saved_rf_bw == 4 || saved_rf_bw == 5)) ic->rf_bw = saved_rf_bw;
+    if (saved_preset >= 0 && conf_v >= 2) ic->preset = saved_preset;
+    if (conf_v >= 2 && (saved_rf_bw == 4 || saved_rf_bw == 5)) ic->rf_bw = saved_rf_bw;
+    if (saved_chroma >= 0 && conf_v >= 3) ic->chroma_smooth = saved_chroma;
```

The preset and `rf_bw` thresholds must stay at 2, or every v0.6.1 conf would lose them. Trade-off: a v0.6.0 user who
really chose chroma smooth on loses that once. `test_phase1b_wiring.py`
(`test_new_settings_defaults_and_conf_version_stays`, line 346) pins the version and must change with this patch.

### 8.6 H1: hook-side receive-only guard (`s2_ap_hook.c`)

1. Allow only the RXDFE dump bases N3 uses (0x50020000) in `get_live_dump_base`, not the 48 MiB window. Otherwise use
   `IQ_DUMP_FALLBACK`.
2. Check `[base, base + 0x60)` against `is_write_forbidden` in `rxdfe_arm_dma*` and `rxdfe_stop_dma`.
3. Make `CMD_W32`/`CMD_W32_BATCH` an allowlist (slot hold 0x73029db0, 4R word 0x7124fff4, gain words).

The AP hook has 7 bytes of ITCM free, so item 1 alone (a compare against one constant) is the only one likely to fit
without moving code. Test plan: `guard_model.c` turned into a host test; `test_batch2_rate30.py`; rebuild with
`build_hooks.ps1` (no `-Install`), then bench H8.

### 8.7 H2–H4: no spin without a yield on a short tail (`s2_ap_hook.c`)

Round `total_out_bytes` down to a whole sample group on entry to `run_iq_stream_i8` (multiple of 8) and
`run_iq_stream_raw` (multiple of `hw_stride`), and in the `run_iq_field_fm` non-CP path leave the loop when
`slot_rem_in < 8`. Test plan: the scratch models become host tests; nothing ships that calls the first two.

## 9. Doc corrections (text only, not applied)

- ANALOG_RESEARCH §37.6/§37.5: AP .text 24,569 B (7 B free), .bss end 0x611f9e60, CP .text 6,908 B (4 B free);
  QUAD `dma_cfg` 0x00103100; 16 B per sample, read at bytes 8..15 with `dup2=1`; DC is a chord fit over 24 probes, not
  an IIR mean; the loop uses `ldrd`, two samples per turn.
- ANALOG_RESEARCH header and line 2408 say DUAL is the default; QUAD is (`s2_sdr_daemon_n3.c:2411`). Line 2320 says
  `exp_pa_prearm` is off by default; it is on unless `no_pa_prearm` exists (`:4619`).
- AGENT_KT §4 "QuadFusion: do not build" is out of date: QUAD4R ships as the default.
- `s2_sdr_daemon_n3.c:2412-2414` says QUAD runs at 20 MHz; `ant_in_use` maps it to AUTO there.
- `sdr_shm3.h:434`: `ovl_gen` is described as bumped whenever `ovl[]` changes, but nothing bumps it.
- `n3_analog_disp.c:175`, `:1054` say chroma smooth starts on (it starts off); `mod_n3_menu.c:24`, `:544` say "Kill
  switch" (configuration opt-out flag); `n3_avc.h` says "Three threads"; `n3_disp_policy.h` header argues FIFO
  as if it were known.
- `test_cvbs_quality.c` "D shipped" config has `weak=0`; shipped `weak_adapt` is 1.
- `n3_cp_offsets.conf` in `device/prebuilt/analog/` starts with a UTF-8 BOM and has no final newline (harmless today:
  line 1 is a comment).

## 10. Hardware check list (for the owner; not run)

Follow the `n3-analog-bench` skill. Read-only checks first, then userspace binaries, then hooks. A/B toggles stay inside
one radio bring-up (AGENT_KT §4). Battery ≥ 40 %. Never write `/vendor`.

```powershell
$adb = "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\Google.PlatformTools_Microsoft.Winget.Source_8wekyb3d8bbwe\platform-tools\adb.EXE"
```

**H0. Start state and backup (read-only).** Expect `running`, `1`, `1`, `ro`.

```powershell
@'
getprop init.svc.dji_glasses
getprop dji.glasses_service
grep -c 0x1c00 /proc/net/unix
grep ' /vendor ' /proc/mounts
'@ -replace "`r`n", "`n" | & $adb shell sh
New-Item -ItemType Directory -Force .\bench\analog-backup-2026-12-20 | Out-Null
& $adb pull /data/dji/analog .\bench\analog-backup-2026-12-20
if ($LASTEXITCODE) { throw 'backup failed' }
```

**H1. Staging the audit daemon** (only for H2 and H5). Build by hand into `build/audit/` (never `build_userspace.ps1`,
which writes `device/prebuilt/analog/`), with the `clang` line of `build_userspace.ps1` and `-o build/audit/daemon.elf`,
then `llvm-strip -o build/audit/s2_sdr_daemon`. Record its SHA-256 here before pushing, push it as
`/data/dji/analog/s2_sdr_daemon`, and compare the hash on the device (`sha256sum`). Restore from the H0 backup at the
end.

**H2. `w32` guard (fix `052a65e`).** With an unguarded tethered session running, send a write to the TX range. The hook
refuses it on any build, so this is safe on main too. Expect `[w32] REFUSED` with the audit daemon and
`[w32] … FAILED` with main.

```powershell
@'
echo 'w32 52080000 0' >> /data/local/tmp/odji/analog.cmd
sleep 1
grep '\[w32\]' /data/local/tmp/odji/sdr_daemon.log | tail -n 2
'@ -replace "`r`n", "`n" | & $adb shell sh
```

Never send an L1C ITCM address (0x71000000..0x711fffff) to a main daemon.

**H3. VOP queue model (decides `exp_disp_latest`).** In one bring-up, with `/data/local/tmp/odji/exp_disp_latest`
**absent**, read 10 `shm3:` lines. A FIFO VOP recycles a frame only after a whole refresh, so `recyc_min_us` ≥ about
16,900 in every window means FIFO; any window well below that means VOP dropped a queued frame (latest-wins)
(`n3_analog_disp.c:603-605`).

```powershell
@'
rm -f /data/local/tmp/odji/exp_disp_latest
sleep 25
grep 'shm3:' /data/local/tmp/odji/analog_disp.log | tail -n 10
'@ -replace "`r`n", "`n" | & $adb shell sh
```

Then `echo 1 > /data/local/tmp/odji/exp_disp_latest`, wait 25 s, read 10 more lines (the renderer re-reads the flag
every 2 s). Pass: `lat_us` p50 falls by about 2.6 ms under FIFO; under latest-wins it must not rise by more than 1 ms.
Remove the flag file at the end.

**H4. First glass-to-glass measurement.** Point the VTX camera at a millisecond timer (or the flash page of the
latency tool). Film the timer and the eyepiece together at 240 fps. Take at least 20 samples per setting, flag off and
flag on, inside one bring-up. Compare each mean with `lat_us` p50 + 8.6 ms (scanout) + camera delay. Expected [modelled]:
about 34 ms (off) and 31 ms (on) plus the camera, NTSC.

**H5. QUAD with B/W FAST (D1), unguarded tethered session only, UI stopped.** Toggle B/W in the menu once and watch
for `20 MHz: ring rate not decodable`. Seeing it confirms D1; switch back to QUALITY at once.

```powershell
@'
grep -E '20 MHz: ring rate|Sparrow2 reset' /data/local/tmp/odji/sdr_daemon.log | tail -n 5
'@ -replace "`r`n", "`n" | & $adb shell sh
```

**H6. S1/S2 evidence (read-only).** Look for a reset logged while the UI was bound or starting:

```powershell
@'
grep -E 'SETUP ERROR|REFUSED|gpio0|dji_glasses came up' /data/local/tmp/odji/*.log 2>/dev/null | tail -n 20
'@ -replace "`r`n", "`n" | & $adb shell sh
```

**H7. RSSI (fix `b221903`).** At two fixed gain indices (for example 2 and 10) on the same transmitter and distance,
far enough that neither overloads (§34.7: level below about 800), `signal_db` in `analog.status` should agree within
about 3 dB. With main the two readings differ by about 21 dB (main counts 16 dB between them; §34.7 measured 37).

**H8. Hook items (H1, H5) only after a rebuilt hook passes the host tests**, through `build_hooks.ps1` without
`-Install`, pushed to `/data/local/tmp/odji/` per the bench skill.

**End: return to `STOCK_DIGITAL`** (CLAUDE.md §2.9). Stop Analog from the app, restore `/data/dji/analog/` from the H0
backup if H1 staged anything, remove `/data/local/tmp/odji/exp_disp_latest`, clean test clips under
`/data/local/tmp/odji/dvr/`, then check:

```powershell
@'
grep ' /vendor ' /proc/mounts
getprop init.svc.dji_glasses
getprop dji.glasses_service
grep -c 0x1c00 /proc/net/unix
getprop init.svc.dji_gfsk_agent
getprop init.svc.sys_perf_log
getprop init.svc.dji_media_server
'@ -replace "`r`n", "`n" | & $adb shell sh
```

Expect `ro`, `running`, `1`, `1`, `running`, `running`, `running`.

## 11. Test results

Windows x64, `.venv` Python, MinGW gcc for host C. All runs are offline.

| Gate | Baseline (`0c7eb48`) | Final (branch) |
|---|---|---|
| `pytest tests` | 1108 passed, 0 failed (466 s) | **1119 passed, 3 xfailed, 0 failed** (517 s) |
| `native_replay` under UBSan-trap (`N3_TEST_CFLAGS="-fsanitize=undefined -fsanitize-trap=undefined -fno-omit-frame-pointer"`) | 18 passed | **20 passed** (+`cmd_reader`, +`mem_guard`) |
| `tests/test_licenses.py` | passed | **8 passed** |
| Golden, full matrix (`N3_AUDIT_GOLDEN_FULL=1`) | — (written from main) | **3 passed** |
| Hooks rebuilt with `build_hooks.ps1` (no `-Install`) | AP 645e4d97…f9dfe, CP e1b323f6…7272a | identical after every commit |
| Daemon, aarch64, shipped flags (`build/audit/`) | builds | builds, no new warnings |

The 3 xfails are the strict model tests in `tests/test_audit_proposals.py` (S1, S3, D1). ASan is not available on this
host: MSVC-target clang has no headers and MinGW gcc has no ASan runtime. The decoder pass did run ASan+UBSan through
llvm-mingw clang on `test_cvbs`, `test_cvbs_quality`, `test_cvbs_weak` and about 48k fuzz fields, with no reports.

Golden check output (final):

```
tests/test_audit_golden.py::test_golden_receiver_side PASSED             [ 33%]
tests/test_audit_golden.py::test_golden_renderer_side PASSED             [ 66%]
tests/test_audit_golden.py::test_golden_renderer_harness_holds_no_analg3n_code PASSED [100%]
======================== 3 passed in 129.96s (0:02:09) ========================
```

Golden changes against main's output: exactly one line, tied to the RSSI fix `b221903` (the harness hashes the
displayed attenuation). The other 3,272 receiver lines and all 396 renderer lines are unchanged.

```
-gain_map codes 8fb835ee7e334cc3 0
+gain_map codes 804381697a1da19c 0
```

Fail-on-main evidence for each fix:

| Commit | Test | On main | On the branch |
|---|---|---|---|
| `b88eb9a` | `test_n3_avc_writer.c` ring exact fill | `FAIL line 178: c.p >= ring.data && c.p + c.len <= ring.data + AVC_RING_BYTES` | passes |
| `052a65e` | `test_debug_memory_commands_never_touch_l1c_itcm`, `sdr/test_n3_mem_guard.c` | pin fails; C test cannot build (no guard) | pass |
| `b221903` | `sdr/test_n3_gain_map.c::test_display_atten` | 24 dB at index 0 instead of 49 (and no gain-path argument) | passes |

### 11.1 Golden refresh for the v0.6.2 decoder defaults

`tools/audit/golden/expected_sdr.txt` was rewritten from the full matrix (`golden_sdr.exe`, MinGW gcc -O3, x86-64) after
three intended decoder changes in `sdr/cvbs/`: the despiker at `DSP_MIN 0.14f` / `DSP_RUN 4` (`cvbs_int.h`), the
default saturation 0 = 100 % (`cvbs.h`, `cvbs_render.inc`) and the lone burst-outlier rule (`cvbs_line.c`,
`bbad`). 1,488 of 3,273 lines moved, all of them decoder stages: 496 each of `dec.native`, `dec.field` and
`dec.canvas`. No radio-side stage (`rate`, `ring_snap`, `scan_slot`, `gain_map`, ...) and no renderer line
(`expected_disp.txt`) moved. `tests/test_goal4_exp_flags.py::test_default_output_hashes_match_main` now checks the tree
against the `GOLDEN[]` table of `test_cvbs_quality.c` and against main's decoder for every case except the six noisy
ones the despiker moved (2, 3, 4, 5, 8, 9).

### 11.2 PAL despiker guard (2026-12-21)

In PAL (`comb_d = 2`) `cvbs_despike_line()` compared a line only with `lam +- 2`, so a moving 2- or 3-row bar looked
like a one-line streak and was notched. It now also needs the line to differ, with the same sign and by more than
`DSP_MIN`, from `lam - 1` and `lam + 1`; if either is not loaded, nothing on the line is flagged. NTSC (`comb_d = 1`)
runs the old loop unchanged. New test: `test_despike_pal_bar` in `test_cvbs.c` (moving 2- and 3-row bars untouched,
the one-line PAL dash still removed, residual as before).

`expected_sdr.txt` rewritten from the full matrix (MinGW gcc -O3, x86-64): 486 of 3,273 lines moved, 162 each of
`dec.field`, `dec.native` and `dec.canvas`, all `pal/` cases with noise: `s0/cnr4`, `s0/cnr6`, `s11/cnr4..20`,
`s12/cnr6..10`, `s13/cnr4..8`, `gap37`, `gap263`, `tilt6`, `detune2`, `cpm8`, `fs7680`. No `ntsc/` line, no `cnr0`
line, no radio-side or renderer line moved, and every moved line keeps its field count. `GOLDEN[]` in
`test_cvbs_quality.c`: cases 3 and 5 (noisy PAL), both already in `V062_DESPIKER_CASES`. Full PAL quality bench
(`test_cvbs_quality full std=pal`, HEAD against the tree): 32 of 193 rows changed, PSNR equal or +0.1 dB, streaks a
field mostly lower (scene 11 CNR 20 shipped 1.80 -> 1.27, WA CNR 8 13.47 -> 8.87), a few slightly higher (scene 11
CNR 14 shipped 28.40 -> 28.73). Offline only; not yet run on the goggles.

### 11.3 NTSC strips of 64/64/64/48 lines (2026-12-23)

NTSC fields are decoded in strips of 64/64/64/48 lines instead of four of 60. The line grid is refitted after each
strip, so its rounding moves. `expected_sdr.txt` rewritten from the full matrix: 1,280 of 3,273 lines moved, 320 each of
`dec.field`, `dec.native`, `dec.canvas` and `dec.stats` (it holds the rows per strip), all `ntsc/` cases. Every moved
line keeps its field count. No `pal/` line, no eight-strip case and no radio-side line moved. Made with GCC on x86-64
Linux, where the decoder before this change (`9f0dbc8`) gives all 3,273 lines of the Windows table. `scale.geom` leaves
out the new `hlinear` field, so `expected_disp.txt` did not change.

### 11.4 Short lines left by a DC jump (2026-12-25)

The spike repair now also mends a stretch of several spikes (`BEAT_*` in `cvbs_int.h`, ANALOG_RESEARCH 27.12). Its first version did so in
noise too, where clicks look the same: 1,257 of 3,273 lines moved, and the quality bench lost up to 5.8 dB (NTSC scene 13, CNR 8, WA). It now
rests above two stray jumps a line. `expected_sdr.txt`: 9 of 3,273 lines moved, `dec.field`, `dec.native` and `dec.canvas` of `ntsc/cpm8`,
`pal/cpm8` and `pal/fs7680`, with the same field counts. With the model of the radio's front end, NTSC and PAL at 6 to 12 dB, the picture is the
same with and without the repair (PSNR within 0.1 dB). `GOLDEN[]` and all 384 rows of the quality bench are unchanged. Made with GCC on x86-64
Linux, where the decoder before the repair (`a17f552`) gives all 3,273 lines of the Windows table.

## 12. Commits

`git log --oneline origin/main..HEAD` before this report's own commit (the report is the next commit on the branch):

```
b221903 daemon: displayed RSSI uses the gain steps measured in ANALOG_RESEARCH 34.7
4fa76cc test: model tests for three audit proposals (gpio0 reset, after-exit stop, QUAD refusal)
052a65e daemon: w32 debug command refuses L1C ITCM, TX registers and the dump-base pointer
b88eb9a dvr: MP4 ring wraps when a chunk ended exactly at the buffer end
7eade1f test: host test for the analog.cmd journal reader (sdr_command_reader.h)
01dbc73 audit: independent antenna-to-photon latency model, NTSC and PAL
1549d93 audit: golden-corpus harness for the analog stack, with main's hashes
```
