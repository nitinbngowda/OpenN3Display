<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Low latency on Goggles N3: rows ahead of the LCD's scan

How Analog keeps its delay short, why, the limits, and what was measured. One Goggles N3 (`e3t_zv300`, firmware `01.00.0900`),
NTSC cameras, 20 to 27 December 2026, unless a line says otherwise. **Live PAL video was never tested.**

**There is no Low Latency Mode, and nothing of ours changes the LCD's timing.** The LCD runs as DJI set it, at 60 or 59.94 Hz ([the two](#lcd-facts-for-further-work)), and each row is drawn just before the LCD reads it. `[LIVE]` on 2026-12-26, one unit and one NTSC
camera: near, at -59 dB, and on a film of a turning camera (ANALOG_RESEARCH §49). The menu, another channel, 20 MHz, recording with DJI's recorder and 59.94 Hz passed too (§50, §54). A picture that breaks up and PAL are still open. The build without the code that changed the LCD's timing passed near on the same day, 5 minutes (§50); weak signal and film were with the build before it.

What came before it was never in a release: the LCD set to the camera's 59.94 Hz, with the modes Standard and Ultra, early rows and `fast_lock`. It was taken out on 2026-12-26 ([why](#removed-the-lcd-in-step-with-the-camera)). The full text about it is in the history of this file, commit `c073040`.

Labels as in [ENGINEERING_PLAYBOOK §1](ENGINEERING_PLAYBOOK.md): `[LIVE]` seen on the goggles, `[OFFLINE]` tested on a PC, `[MODEL]`
simulated or calculated, `[ASSUMPTION]` not checked. Unless a line says otherwise, `[LIVE]` here means started from the PC over
USB. It covers what the line says, not the whole list of PLAYBOOK §5.2.

Read the numbers with these boundaries in mind:

- Only the camera counts include the whole path from light to light. Every other number ends at the submission to
  `VIDEO0`, at a VSYNC or at a buffer change, and stage times do not add up to a glass-to-glass figure.
- Results of different sessions were not paired. Compare two schedules against the signal's own field clock: the last
  samples of a field arrive in USB packets about 1 ms apart, so the arrival time itself moves by ±0.6 ms.

## Rows ahead of the scan, the normal way

**Why.** Waiting for whole pictures costs a pilot the most: a field was drawn only when it was complete, and then waited for the next refresh. Changing the LCD's
rate to the camera's made that wait shorter, but every correction can make the picture jump sideways ([film](#removed-the-lcd-in-step-with-the-camera)),
and how often one is due depends on the camera and the goggles. Here nothing is corrected. The LCD keeps its own time and any camera may slide past it.

**How.** `VIDEO0` reads a surface row by row with the scan ([the film of the scan](#the-film-of-the-scan), `[LIVE]`). So a picture is handed over about 3 ms before a VSYNC with nothing
drawn in it, and each block of 16 rows is drawn when the receiver has decoded it, before the LCD gets there.

- **Which picture** (`n3_scan.h`): at most one new one a refresh, always the oldest newer one. It goes out only if all its rows will be in time, judged by how the fields before it came in
  (`need_us`). Otherwise the last picture is shown for one more refresh.
- **Two clocks:** an NTSC camera is 0.1 % slower than the LCD at 60 Hz, so one picture is shown twice about every 17 s. At 59.94 Hz it hardly slides, so the wait stays what it was at the start, short or up to a refresh. PAL has 50 fields and 60 refreshes: 10 a second are shown twice, as at any 60 Hz.
- **Late rows:** 0.9 ms before the LCD gets to a row that is still not decoded, it is taken from the last complete picture, for that refresh. After that pictures go out with up to 4 ms more reserve,
  which wears off again; a field that breaks off does not count for that. If the drawing itself was held up and the LCD has passed it, it goes on 64 rows ahead of the scan. The rows
  between show an older picture for that refresh. If over 25 % of the pictures have late rows in three reports in a row, whole pictures for 30 s.
- **If `VIDEO0` keeps every surface** for 250 ms, the renderer ends with `VIDEO0 frame recycle timeout`, as with whole pictures, and the launcher brings DJI's picture back.
- **Who draws** (`n3_scan_out.h`): a thread of its own on core 3, one FIFO priority above the main loop. The main loop starts it after a whole picture and stops it for the menu,
  a message card, a channel search, no signal or a lost VSYNC clock.
- **At a start** whole pictures come first: the VSYNC's clock needs 256 refreshes, about 4.3 s. Their mean period also
  tells which of DJI's two timings runs, and so when each row is read. At any other rate it stays with whole pictures. Until 2026-12-27 it did that at 59.94 Hz too (ANALOG_RESEARCH §54.4).
- NTSC fields come in eight strips of 30 lines for this, PAL ones in four, as before.

`[MODEL]`, from the simulator (`test_n3_scan_out.c`: made-up camera, receiver, VSYNC stamps, `VIDEO0` and LCD; the drawing code is the real one). From the antenna to the LCD's row 540, for the middle of a field:

| Camera | Mean | Longest | |
| --- | ---: | ---: | --- |
| NTSC, also 100 ppm faster or slower | 14.9 ms | 22.6 ms | one picture twice in 17 s, none put together from two |
| 60.00 fields a second | 11.1 ms | | |
| 262 lines | 17.7 ms | 26.0 ms | |
| PAL | 21.0 ms | 29.4 ms | 10 shown twice a second |
| NTSC, the LCD at 59.94 Hz | 9 to 20 ms, by the phase at the start | 24 ms | none twice |

Not in there: the camera and the LCD's response. The same limits as for the film of the scan hold: one unit, only rows 60 to 947 were filmed. The simulator calls the drawing part without its thread. Starting and stopping the thread
again and again (menu, clip, no signal) ran on a PC only (`test_n3_scan_thread.c`) `[OFFLINE]`; on the goggles it started once in each of four sessions.

## What the decoder does

| | NTSC | PAL, or a standard not known yet |
| --- | --- | --- |
| Decoder | HYBRID, with the user's deinterlacer (ADAPTIVE by default) and filters | the same |
| Strips, lines | eight of 30; with whole pictures (`no_rows_ahead`) 64/64/32/32/24/24. The last strip's rows are handed over while it is drawn | four, handed over whole |
| ADAPTIVE's rows | shared over the decode threads | on the decode thread |
| Scaling | cubic | the same |
| Antennas, status line, colour | as set | as set |

- **`analog.conf`:** a `low_latency=` of an unreleased build has no effect. A saved `preset=` is not read: Quality (the older decoder, about 36
  pictures/s) runs only after `set-preset 0` in `analog.cmd`, until the next start. The Decoder tile is gone.
- **The picture against v0.6.3** `[OFFLINE]`: not the same bytes, because the line grid is fitted again for each strip. With six strips on a clean signal at most 0.0075 % of
  the bytes are more than two codes off, at CNR 10 dB up to 1.26 %, at 6 dB up to 12 %. Neither is better: 48 cases against the clean picture differ by
  -0.008 dB PSNR on average, -0.1 dB at worst.

## Changes that are on for every picture

Times are `[LIVE]`. "Same bytes" is `[OFFLINE]`.

| Change | Effect | Where |
| --- | --- | --- |
| The three scaler threads share the last rows, and a field is drawn as soon as the renderer wakes | decoded field to `VIDEO0`: p50 -0.17 ms, p95 -0.10 ms (Standard). Same bytes | `tail_take` |
| The I/Q thread first publishes the sample the decoder waits for | about -0.08 ms at p50 and p95. Same bytes | `iq_cut_at_need` |
| The interpolated FP16 samples are used again in the comb | USB to `VIDEO0`: median -56 µs, p95 -121 µs. Same bytes; 183,296 B more decoder state. In the merged decoder the lines `hx` of ANALOG_RESEARCH §44 do this | `hx` |
| The status line's blends are kept between pictures | decoded field to `VIDEO0`: p50 -0.54 ms, p95 -0.80 ms. Single slow pictures remain (17.9 ms cached, 13.5 ms uncached). About 700 KB | `n3_ui_cache.h` |
| What is new on the picture (menu, message, status line) makes only the rows under it be drawn again, not all rows below it | the first picture with the menu open goes out about 7 ms sooner `[MODEL]`. Same bytes. Not timed on goggles | `overlay_again` |

What the filters cost `[LIVE]`, in the closing decode / USB to `VIDEO0`, median, strong signal: Streak filter +532 / +938 µs, Mono comb in monochrome
+346 / +316 µs, Weak-signal adapt +8 / +8 µs, Chroma smooth within the variation. This was with whole last strips. `[OFFLINE]` Chroma smooth finishes a strip's
borders after the render; its last rows now go out early too, with the same bytes.

## The end of the field

The last strip can only start when the field has ended, so a shorter one is ready sooner. 24 lines is the least that three
threads still share. The columns Standard and Ultra are the two modes that were taken out; both ran these strips.

| Strips, Dual, µs `[LIVE]`, BOB, no filters | Standard: last samples to `VIDEO0` p50 / p95 | Ultra: last samples to lower rows drawn p50 / p95 | Decoding per field |
| --- | ---: | ---: | ---: |
| 64/64/64/48 (the old Off) | 2202 / 2432 | 2890 / 3082 | 7163-7302 |
| **64/64/32/32/24/24** | **1503 / 1707** | **1498 / 1778** | 7380-7484 |
| 8 of 30 (`exp_strips8`) | 1568 / 1826 | 1860 / 2124 | 7542-7688 |

The rows of the last strip also go to the renderer while the strip is decoded (`cfg.rows_done`, `tail_follow`) `[LIVE]`: 0.37 ms sooner at the
submission in Standard, with the same bytes.
`[LIVE]` In Off, 64/64/64/48 instead of four strips of 60, together with the shared last rows: p50 4.07 to 3.76 ms, p95 4.86 to 4.41 ms from the signal's
field clock to `VIDEO0` (one 50 s run, old and new in turn every second).
**How long the strips take with ADAPTIVE, all filters and Quad at 20 MHz is not measured.**

## Removed: the LCD in step with the camera

With 2145 x 1155 total pixels instead of 2200 x 1125, at the same pixel clock, the LCD runs at the camera's 59.94 Hz, and a finished picture always waits equally long. This worked `[LIVE]`: 2.86 instead of 7.81 ms (median)
from `VIDEO0` to the display's buffer change. It was given up for what it needs:

- **The two clocks still drift**, by 8.5 ppm with the one camera measured. Every few minutes the timing has to be corrected, how often depends on the camera and the goggles.
- `[LIVE]` **Many changes can be seen**, 30 of the 72 on a film (2026-12-25): the picture jumped sideways for 1/60 to 1/30 s, or was scrambled for about 0.07 s, at 19 of 24 changes back to 60 Hz and at 9 of 12 without a delay; with a delayed
  restart of 2, 4 and 6 ms at 0, 0 and 2 of 12. In other films the panel went black for about 70 ms at 1 of 696 changes made in the controller, and at 38 of 450 made by the driver.
- `[LIVE]` **About 1 change in 100 left the panel's link failing.** Left alone, that hung the goggles after about three minutes.
- It took a process of its own, writes to display registers, and a way back to 60 Hz for every kind of crash: about 1,800 lines of code.
- Rows ahead of the scan wait less, and need none of this.

**Early rows and Ultra** sent a surface before its lower rows were drawn, with the LCD in step. Rows ahead of the scan do the same for every row, at 60 Hz.

## Experimental: rows ahead of the scan with the LCD in step

Rows ahead of the scan wait as long as the two clocks happen to stand: at 60 Hz the wait slides through a whole refresh and one picture is shown twice every 17 s. Here the control that was removed is back (`n3_lcd_phase.h`), always on with a steady NTSC camera, and holds the LCD at a phase where the rows are just in time.

- **The phase** is learned from the fields: the renderer says how early the VSYNC may come with every row in time (`scan_least_of`, `n3_lcd_rows_least`). The lock aims 2.2 ms above that, and a phase from 0.8 to 3.6 ms above it is left alone.
- **Drift is corrected without going back to 60 Hz** (`n3_lcd_step`): some frames have 1156 or 1154 lines, which moves the phase 14.4 us a frame. It still takes two changes of the timing.
- A camera that drifts more than about 32 ppm, or one with PAL, gets DJI's timing. So does every session where DJI's own 59.94 Hz runs already.
- `[OFFLINE]` From the antenna to the LCD's middle row, simulated: about 8 ms, against 14.9 ms on average and 22.6 ms at most at 60 Hz. After late rows it is a refresh more until the picture catches up.
- `[LIVE]` 27 December 2026, one N3 and one NTSC camera, tethered: 4 min in step, then 67 s with `no_lcd_step`, same build and channel, before `scan_guess` and with the same limits of the phase as now. From the end of a field to the VSYNC that shows it: 6.5 ms less in step. 14,752 pictures at 59.4 fps or more, 1 with late rows. Seven times a field came late and the picture was a refresh behind for about a second. The wait is from the log; nothing was filmed.
- `[LIVE]` A session of 5 min before that saw one correction (2.2 ms, camera at -5.3 ppm), without a failure of the link. The picture was a refresh behind 37 % of that time, because catching up needed 240 fields in a row with time to spare. In step 60 are enough now, and a few without only delay it (`SCAN_AGAIN_STEP`).
- `[LIVE]` 15 min in step, the limits still 0.8 ms closer: 55 pictures left out, 22 to 23 fields a minute too late once the phase was less than 0.9 ms above the least one, 58.9 fps in the worst report. With 1.5 to 4.3 ms: 54,474 pictures, 1 with late rows, 6 left out, 59.4 fps or more, one correction, no failure of the link.
- **The next field goes out before it begins** (`scan_guess`): in step with a steady camera its picture is sent 5 ms before the VSYNC, and the rows follow. Three fields in a row that are not on time, or a gap, end that, until 30 are. So the phase can be 0.7 ms closer. The price: a field that is too late has a strip of the picture before, for one refresh, where a whole picture was repeated before.
- `[LIVE]` 28 December 2026, the same generator and way of counting as in the next line, 15 min in step: 54,240 pictures, none repeated, left out or with rows of two fields in the numbers, `rows_late` 2, 59.4 fps or more, six corrections. In another run 5.7 ms earlier on average than at 60 Hz (100 s against 60 s).
- `[LIVE]` 28 December 2026, a generator that numbers its fields instead of the camera, the numbers read back from the surfaces that went to the LCD (not from its light): 6 min in step, 21,840 pictures, none repeated, left out or with rows of two fields, 59.4 fps or more, two corrections (generator at 19 ppm). One was left out about 7 s after the lock, before the count.
- `[LIVE]` Earlier versions, 27 and 28 December 2026: sent 1.8 ms before the VSYNC, and ended by a single late field: 58.5 fps in the worst report of 15 min, 16 pictures with late rows (camera). Sent 3 ms before: 2 repeated and 1 with old rows in 4 min (generator); for one of the two the thread had woken up 2.1 ms late, the other is not explained. Sent 5 ms before, with the camera (28 December 2026, this bundle on v0.7.0): 7 min in step in two sessions, the second with a torch and movement: 26,041 pictures, 2 with late rows, none left out, 59.4 fps or more, 7.7 ms earlier on average than 1 min at 60 Hz (from the log). No correction was needed (camera at -5 to -7 ppm).
- **What is written above about changes still holds:** some can be seen, and about 1 in 100 left the panel's link failing, which the watcher repairs. Three sessions on goggles are too few to see that.

The bench file `no_lcd_step` turns it off.

## Glass to glass

`[LIVE]` Light to screen, counted in 240 fps frames (4.17 ms each) from a torch, NTSC on F1, two antennas, tethered, 24 December 2026:

| Mode | Frames | Mean |
| --- | --- | ---: |
| Standard | 12 14 13 12 14 12 | 53.5 ms |
| Ultra | 10 13 11 11 12 13 12 12 | 49 ms |

The difference, 4.5 ms, has an error of about 5 ms. Both modes are gone. Whole pictures at 60 Hz were not counted in this session, so these figures give no gain.

`[LIVE]` **Rows ahead of the scan** were filmed on 27 December 2026 (build 4849ca3): 29.6 ms on average over 42 flashes at 120 pictures a second (95 % 27.7 to 31.4, single ones 12.7 to 44.1), one analog camera, one N3. No log confirms the
mode (Quad and 20 MHz were asked for). It is another film and setup, so the two cannot be compared.

## Not tested, or open

- With rows ahead of the scan: a picture that breaks up. The list: [AGENT_KT §7.2](AGENT_KT.md), item 13.
- Live PAL. Its strips and I/Q cut points ran on synthetic signals only.
- More than one N3, and more than one camera.
- The delay from light to light in the same setup as v0.6.3, and with more than one camera.

## For the bench

Files in `/data/local/tmp/odji/`. None is needed in normal use.

| Switch | Effect | Read |
| --- | --- | --- |
| `no_rows_ahead` | whole pictures, in the receiver and the renderer, still at 60 Hz. To compare with | at start |
| `no_lcd_step` | the LCD keeps DJI's timing (experimental part above) | at start |
| `no_tail_overlap`, or `set-tail-overlap 0` in `analog.cmd` | the last strip goes to the renderer whole | at start / at once |

`exp_race` (`n3_vsync.h`) works only with `no_rows_ahead`. `exp_di_par` is gone: what it did is normal now.

A line every 2 s in the renderer's log says how pictures get to the LCD (the numbers here are made up):

`state: timing=rows missed=na vsync_wait_us=-1100 vsync_late_us=0 lat_p99_us=0 ant=QUAD ants=QUAD4R load=9% rows=ahead pictures=120 ...`

| Key | Meaning |
| --- | --- |
| `timing=` | `rows`: rows ahead of the scan. `whole`: whole pictures |
| `missed=` | refreshes that a late push missed in these 2 s, with whole pictures. Near the transmitter about 0 to 2 `[MODEL]`. `na` with `timing=rows`, with the menu open, without NTSC, or just after a change of the way |
| `vsync_wait_us=` | mean time from the end of a field to the VSYNC that shows it `[MODEL]`. Below 0: the VSYNC came before the end of the field. `lat_us` stops at the push and leaves that wait out |
| `vsync_late_us=` | the latest VSYNC stamp of these 2 s against their own pace. Above about 500 the stamps wait for a busy core, and `missed` is not exact. With whole pictures only: 0 with `timing=rows`, where `clock_late_us=` says it |
| `lat_p99_us=` | the 99th percentile that belongs to `lat_us` |
| `load=` | the renderer's main thread, in % of one core, without its two helpers |

Not with `no_rows_ahead`. With `timing=rows` `lat_us` is 0/0: a picture is handed over before it is drawn. `fps=` counts what was sent, not what was decoded.

| Key | Meaning |
| --- | --- |
| `rows=` | `ahead`: it runs. `whole`: whole pictures now (menu, no signal, too many late rows). `no_clock`: the VSYNC's clock is not known yet, or the VSYNCs do not come at 60 or 59.94 Hz |
| `pictures=` | sent in this way in these 2 s |
| `held=` | refreshes that showed the last picture once more |
| `rows_late=` | pictures with rows of the picture before, or drawn too late |
| `left_out=` | pictures never shown, to get back a refresh that a stall had cost |
| `close=` | pushes that ended under 1.25 ms before their VSYNC: they may have missed it |
| `behind_rows=` | rows drawn after the scan had begun them. Has to be 0 |
| `need_us=`, `extra_us=` | how much later than the scan's own pace a field comes in; the reserve added after late rows |
| `slow_us=` | the longest standstill of the drawing thread, µs: in a push / drawing a block / beyond the longest wait it asked for (up to 4 ms late after the receiver woke it is not seen) / for the main loop's lock |
| `log_us=` | the longest write to the log file, µs, on its own thread. Missing with the bench file `log_direct` |
| `rows_load=` | the drawing thread, in % of one core. `load=` is the main loop on the same core, without it |
| `clock_late_us=`, `clock_lost=` | how late the VSYNC stamps are, mean and most; how often their clock began anew |

A change made in the menu is logged as `menu: name = value`.

### The film of the scan

`n3_scan_film` answers one question: how late may a row still be written into the surface that the LCD is drawing? It is not in the bundle, runs with DJI's UI stopped, refuses beside a session, and brings the UI back, also when the connection to the PC ends meanwhile.
Each refresh gets a new surface, and eight blocks in it get their new colour 12, 8, 4, 3, 2, 1.5, 1, 0.5, 0 and -1 ms ahead of the scan (the number in the picture). White and red blocks were in time, black and grey ones too late; -1 ms has to be
black. The film shows how far ahead of its scan the display reads.

`[LIVE]` on the bench, 2026-12-26, one run at DJI's 60 Hz, filmed at 120 pictures a second: all blocks were in time from 12 down to 0.5 ms, and all were too late at 0 and -1 ms, in both rounds and in every picture between the changes. The rows were in memory 476 to 501 µs ahead
at 0.5 ms and -32 to 1 µs at 0; the log counts no disturbance. So `VIDEO0` reads the surface itself, row by row with the scan, no earlier than about 13 µs + 14.8 µs a row after the VSYNC callback. A row written after the push is shown in the same refresh.

What this run does not show:

- The times count from the VSYNC callback plus 33 lines (489 µs). A constant offset of the callback stays hidden; a renderer on the same callback has the same offset.
- Only rows 60 to 947 were tested, not the first 60 and the last 132. At 2 and 1.5 ms the first block cannot be shown.
- `VIDEO0` was alone: no radio, decoder, second plane or recording, and 0.2 MB of new rows a refresh, not 3.1 MB. The reserve that the renderer needs has to be measured in the renderer.
- It shows which rows were read, not when the LCD lights them. No delay was measured.

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File device/analog-sdr/film/build_scan_film.ps1
adb push build/n3_scan_film device/analog-sdr/film/n3_scan_film.sh /data/local/tmp/odji/
adb shell "chmod 755 /data/local/tmp/odji/n3_scan_film; sh /data/local/tmp/odji/n3_scan_film.sh 2 4" > film.log
adb shell "rm -f /data/local/tmp/odji/n3_scan_film /data/local/tmp/odji/n3_scan_film.sh"
```

`film.log` has the real lead of the rows for each number, and what disturbed it: late rows, late pushes, surfaces shown twice (a short white flash among black blocks), late VSYNC stamps.

The logs of the eight sessions before the last are in `/data/local/tmp/odji/old_logs/<number>/`, the highest number the newest, at most
256 KB a file. The PC app's report takes them along. `[OFFLINE]`

## Tried and dropped

All `[LIVE]` on the bench.

| Idea | Result |
| --- | --- |
| Wait until 1.5 or 3.5 ms before the predicted VSYNC | more drops and repeats |
| Hardware scaling | `VIDEO0` returned -1001, no V2D node found |
| Following the camera with small porch changes (one line more or less) | every change by the driver leaves a gap, and no QSync backend was found |
| Last strip of 24 lines behind three of 72 | p50 3.18 to 3.85-4.05 ms: the decoder starts it late |
| First 24 of the last 48 lines scaled early | p50 +258 µs, p95 the same |
| One helper thread instead of two in the last strip | slower (row rendering), or no gain (sync and line loading) |
| Fixed 52/24/24 split of the scaler threads | faster than 42/29/29, replaced by the shared rows |
| 128-pixel blocks in the FP16 renderer | no stable gain |
| Adaptive comb in explicit NEON | -42 µs median once, then one of 960 live rows differed |
| Polling for the commit instead of sleeping | 20 µs, for 0.7 ms of FIFO CPU time a field |
| M7 sends a USB slot at once (synchronous callback) | ready to call 473 to 0.3 µs, but it holds the producer for 60 µs each time |
| M7 stream task sends the slots itself | samples 0.24 ms earlier, but 1.4 ms more decoding a field and p95 0.40 ms later |

## LCD facts for further work

From `/proc/display`, the device tree and static reading of the stock libraries on this firmware. The code uses only the refresh time, the lines, and the lines before row 0 of the first two points (`n3_scan.h`: `scan_lcds`).

- `VOP0` drives the panel: 148.5 MHz, 1920 x 1080 active; horizontal front/back/sync 190/88/2 and vertical 12/31/2, total
  2200 x 1125. The change to 59.94 Hz altered only the front porches, to 135 and 42 `[LIVE]`.
- **DJI has a second timing for the same panel** `[LIVE]` 2026-12-27, from `/proc/display/timing`: 59.940277 Hz, the same 148.5 MHz, horizontal 204/88/2, vertical 20/17/2, total 2214 x 1119. It ran after an O4 drone had linked
  and stayed in every session of that power-on. After a power-on without a drone it was 60 Hz.
- `ioctl 0xc4204423` sets and `0xc4204424` reads a detailed timing: 0x420 bytes, 13 timing words at +0x18. It works
  on a running port and restores the numbers, not the profile name.
- The pixel clock's PLL also is a possible parent of the eMMC and DSU clocks: do not change it.
- The HAL has modes that follow another VOP or an external VSYNC, but no software trigger for an external VSYNC was found, and
  its QSync entry is empty. There is no hardware genlock to the camera: Analog arrives as samples over USB.
