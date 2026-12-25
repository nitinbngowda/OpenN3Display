<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# Analog CVBS sync through weak signal

Status: experimental. Live observations are from one DJI Goggles N3
(`e3t_zv300`, firmware `01.00.0900`) and one NTSC camera on A1 (5865 MHz).
PAL and longer fades were exercised with synthetic samples. The weak-signal
clips document visible behavior. A separate high-speed recording was used for
the clean-signal latency comparison below.

## Clean-signal glass-to-glass latency

The comparison used the same Ratel 2 camera, SpeedyBee TX800 transmitter
and NTSC channel A1 (5865 MHz). A phone recorded at 240 fps. One frame of
the recording represents 4.17 ms. The latency is the number of recorded
frames separating the source event from its appearance on the receiver's
display, multiplied by 1,000 / 240.

| Receiver or build | Frames at 240 fps | Approximate latency |
| --- | ---: | ---: |
| Conventional analog receiver | 11 | 45.8 ms |
| OpenN3Display v0.5.0 on Goggles N3 | 16 and 19 | 66.7 and 79.2 ms |
| Sync holdover before the v0.6.1 rebase | 16–18 | 66.7–75.0 ms |
| v0.6.1 + sync holdover on Goggles N3 | 17–18 | 70.8–75.0 ms |

The tester reported 17 to 18 camera frames after the v0.6.1 rebase.
This falls within the earlier holdover range. No worsening was observed
after rebasing. There is no paired stock v0.6.1 measurement to isolate
the effect of holdover on that release.

The baseline and branch readings overlap at the approximately one-frame
resolution of the measurement. This comparison found no clear increase in
clean-signal latency. The receiver model and full per-trial data were not
recorded in the report, so the ranges should not be read as averages or as a
statistical equivalence test. Recovery latency and false detections during
weak-signal fades remain unmeasured.

## What the decoder does

- Follow accepted H-sync edges while the signal is clean. Learn a separate
  long-term line period from well-supported fits with low residual error.
  Observed offsets outside ±100 ppm of the standard are excluded from that
  estimate. The measured offset is relative to the receiver's sample clock.
- Keep the predicted horizontal and vertical timing through a fade. In weak
  strips, render live luma from the predicted active part of each line. Rows
  crossing transport holes use the existing concealment. H-sync coverage is
  still measured from accepted pulses.
- Confirm an alternate grid in independent sample windows using H timing and
  recognizable VBI, then install the confirmed grid directly. A verified
  vertical shift can move the field origin and parity without resetting the
  horizontal clock.
- Use a repeated sync-tip and porch pattern over multiple lines to recenter
  the picture. Apply the correction between fields. A strong, distant
  candidate can use a larger step after three consistent field observations.
- Keep the grid without a wall-clock timeout while the sample stream stays
  continuous. A confirmed replacement, stream change, or invalid sample
  history can still reset it. Without usable picture samples the output can
  still be noise.
- After an antenna change on the same channel keep the line period, the levels
  and the field cadence. Only the place in the new samples is unknown: it is
  found by adding up a whole field at the known period, so no single line has
  to be readable (`cvbs_carry_on`). If nothing stands out clearly enough, the
  usual search from nothing runs as before.

`[OFFLINE]` A recording in pit mode with noise added to its FM codes (the sync
is 24 codes high), the decoder restarted at 12 places with 60 to 68 ms lost,
time until the first field in its right place:

| Added noise (codes, 1 sigma) | Search from nothing | With the known rhythm |
| ---: | --- | --- |
| 0 | median 40 ms, worst 48 ms | median 26 ms, worst 34 ms |
| 14 | median 109 ms, worst 352 ms | median 26 ms, worst 33 ms |
| 18 | 11 of 12 not within 500 ms | median 26 ms, worst 33 ms |
| 24 to 40 | none within 500 ms | median 26 ms, worst 33 ms |
| 60 | not run | median 93 ms, worst 330 ms, 4 of 12 with a field in a wrong place |

`[LIVE]` 2026-12-25, one N3, Standard, NTSC on 5780 MHz, transmitter in pit
mode, eight changes between Dual, Ant 2 and Ant 3 with each build. Tuned 1 MHz
beside the channel, close to where sync was lost, -55 to -60 dB: 2 or 3 fields
missing after each change before (22 in all), 1 after seven of them and 2 after
one now (9 in all). On the channel, -48 to -57 dB: 1 or 2 before, 0 to 2 now.
Decoder time was the same, about 5.4 ms. The 5 s loss seen once at -72 dB did
not come back with either build, so its cure is shown by the replay only. The
radio's own pause of 50 to 68 ms stays.

With noise alone it never locked. Limits: with a strobe light and noise
together some fields land in a wrong place first, where the search from nothing
mostly finds nothing at all.

## Bench history

| Experiment | Result |
| --- | --- |
| Initial 30-second holdover | The native menu still ran the older installed daemon. The PC session showed dropouts and reacquisitions, so neither negative visual result isolated the new path. Later tests used the PC launch path and verified the running diagnostic version. |
| HSYNC2, diagnostics on the display and in the log | PROVEN on N3: the recording showed bands in `COAST STATIC` while the H period was still valid. That output used raw samples at a fixed spacing. Separately, eight vertical checks reset the horizontal grid. In the first visible event, full acquisition took about 2.26 s after the reset. |
| HSYNC3, independent vertical realignment | PROVEN on N3: 13 vertical corrections retained the horizontal grid. Seven separate `new_grid` resets remained. One discarded the reference after 11.42 s without accepted H pulses. The tester still found the overall picture poor. |
| HSYNC4, clock diagnostics | Synthetic +50 ppm verified the independent observed and applied estimates. This version was built locally. The clock diagnostics were first used on hardware with HSYNC5. |
| HSYNC5, confirmed alternate grid and live luma in COAST | PROVEN on N3: recognizable picture survived in monochrome during fades. A gray startup with about −30 dB was traced to a disconnected camera. A later valid test showed sideways drift and wrap before reset. Logs showed the last weak fit moving from roughly −11 ppm to −24 ppm and an explicit timeout at about 30 s. |
| HSYNC6, stable clock, blanking correction and no timeout | The tester reported much better weak-signal behavior. The phone clip showed a horizontal band with parts of the scene at different heights. The log showed vertical corrections as large as 114 lines without a corresponding H reset. |
| HSYNC7, hold vertical on poor H coverage and defer lateral correction to field boundaries | The tester reported the new desync was resolved. The log located the blanking interval with an error of 29.8 µs, close to half an NTSC line, but applied just 0.75 µs per correction. |
| HSYNC8, quicker recentering | Synthetic tests passed with a blanking interval offset by ±28 µs. High-confidence candidates far from the edge can use a 2.5 µs step. The build was installed on one N3 and the tester reported a favorable overall result. Recovery time and false detection rate at range remain unmeasured. |

One remaining symptom is a flash at intermediate signal strength. An HSYNC7
log showed consecutive fields about 16 ms apart switching between zero and
240 predicted luma rows without a reset. Different contrast or color behavior,
and RF gain changes, remain possible contributors. Field-level hysteresis and
consistent luma levels are follow-up work.

## Troubleshooting build

Use the usual Android NDK and build script. The switch produces a separate
userspace build under `build/analog-troubleshoot`. The normal packaged
binaries and their manifests are untouched by this command.

```powershell
./device/analog-sdr/build_userspace.ps1 -SyncTroubleshooting
```

Use the diagnostic daemon in a development installation of Analog. After
reproducing a fade, capture the session log before starting Analog again.

```powershell
adb pull /data/local/tmp/odji/sdr_daemon.log
```

- `[hsync]` reports grid transitions and accepted corrections.
- `[hsync-clock]` samples clock fits and use of the trusted period.
- `[hsync-field]` samples abnormal fields with predicted start and end sample
  positions, horizontal coverage and rendered luma rows.

The shipping build omits these new logs. Both builds retain the project's
existing operational logs. Neither build adds a sync HUD to live video or
recordings. Start with a clean NTSC picture for 10 s, then fade progressively
and recover. Repeat with the same channel, transmitter and antenna settings.

## References

- [Tinkerglass sync measurements](https://github.com/tinkerglass-org/tinkerglass/blob/main/mods/analog/SYNC.md).
  Reference for the technique and the measured failure modes. No code was copied.
- [SDRangel ATV demodulator](https://github.com/f4exb/sdrangel/blob/master/plugins/channelrx/demodatv/readme.md).
  Reference for luma-only and automatic loss-of-color handling.
## Engineering basis

| Reference | Relationship to this change |
| --- | --- |
| [TI TVP5150AM1 video decoder](https://www.ti.com/lit/ds/symlink/tvp5150am1.pdf) | The device uses a line-locked sampling PLL, describes weak-signal acquisition and exposes horizontal, vertical and color lock separately. This supports separating line-period confidence, field origin and color decisions. |
| [TI LM1881 sync separator, section 8](https://www.ti.com/lit/ds/symlink/lm1881.pdf#page=8) | The separator exposes back-porch and field timing as different signals and integrates broad vertical pulses. Its default vertical pulse covers an unusually long input sync pulse without serrations. The software likewise treats VBI and repeated tip/porch structure as distinct evidence. |
| [Analog Devices ADV7180, features and Color Kill Enable](https://www.analog.com/media/en/technical-documentation/data-sheets/adv7180.pdf#page=38) | Its mini time-base corrector tracks line length, and the color killer uses consecutive observations before enabling or suppressing chroma. This gives hardware precedent for timing recovery and useful monochrome output. The persistence rule is also a reference for investigating flashes. |
| [vhs-decode technical breakdown](https://github.com/oyvindln/vhs-decode/wiki/technical-breakdowns#time-base-correction) | The offline decoder separates field timing and resampling from chroma decoding and can estimate sync from earlier fields. The N3 applies a causal version with bounded corrections while it receives new samples. |

These references motivate the architecture. The ±100 ppm learning gate,
acceptance windows, field counts and unbounded COAST duration are local design
choices. The cited devices do not validate those values or show that picture
detail survives when the received samples contain no usable video.

### Recovery tuning for a stationary blanking band

After three fields agree on a strong horizontal blanking interval, the correction limit doubles for each 7 us of phase error, up to 12 us per field. The step is capped at half the measured error and takes effect at the next field boundary. Sparse H-sync detections do not clear the blanking evidence. The correction changes horizontal phase while preserving the line period.

With sufficient horizontal coverage, four missed vertical checks trigger a wider search on the active H grid. Two vertical blanking intervals with valid field spacing are required.

When H coverage is below 40%, three consistent, strong horizontal blanking observations allow a vertical search at the measured H phase. This search requires a higher sync pulse duty and two vertical intervals at field cadence. If cadence was already learned, both intervals must match it. The V correction preserves the active horizontal phase and line period. A synthetic NTSC case combines a 20 us H phase error with a 17-line V offset and zero tracked H edges.

In an NTSC phone recording around 1:10–1:22, the side seam stayed near mid-picture while the scene rolled vertically, then the picture aligned as colour returned. The bench log also showed horizontal phase estimates of both signs during weak reception. To reduce the influence of picture content in any one strip, the decoder now folds samples from across the entire field and casts a single horizontal blanking vote at field close.

A later NTSC run held fields at 263 lines for roughly 31 seconds after conflicting vertical realignments. Compared with alternating 262 and 263 lines, that adds about 30 lines of vertical drift per second. Once cadence is confirmed, a wide vertical search now accepts realignment only when the detected period and interlace agree with it. A successful realignment preserves the confirmed cadence and its lock. A fresh grid acquisition can establish a different cadence.

### NTSC recovery when broad pulses disappear

Two fields can agree on the horizontal edge while the broad sync pulses
blend into vertical blanking. On the second bench capture the first
pulse-train search failed at all four slice levels. With confirmed
525-half-line interlaced cadence, the fallback checks for a dark interval
followed by picture and a back-porch transition on the candidate grid.
It requires the transition in two fields separated by 262 or 263 lines.
The 22-line offset is empirical for the tested source.

Replaying the sync routines with reconstructed starting levels and grid
gave +31.28 us / -15 lines and +22.84 us / +128 lines on the two captures.
Flat input, noise and a repeating horizontal profile without vertical
blanking produced no correction in the bench controls. The tester confirmed
recovery on N3 before the v0.6.1 rebase. Both replay results survived the
rebase.

### Reproducing the simultaneous H/V slip

The default host suite models both offsets above with a dark porch,
22 blank lines and no broad pulses. At slice midpoints -35, -30 and -25
it checks both axes (within 1 us horizontally, exact line vertically),
one realignment and unchanged line and field periods. A repeated band
with zero or one vertical interval must earn horizontal votes without
moving the grid. These models contain no camera imagery.

To run those checks and replay the original local BBD1 captures on a
little-endian host, use the following commands from the repository root.
The captures are not distributed. Their SHA-256 prefixes in argument
order are `b7a3489188cff6e5` and `afca5aff93141671`.

```sh
cd device/analog-sdr/sdr/cvbs
cc -O2 test_cvbs.c cvbs.c cvbs_sync.c cvbs_line.c cvbs_field.c cvbs_yuv.c -lm -o test_cvbs
./test_cvbs --raw /path/to/backdump-run.bin /path/to/run1502.bin
```

Both captures passed at all three levels. Disabling the blanking fallback
in a temporary build broke both positive models and the second capture
at every level. The first capture still recovered. This replay assumes
a previously locked grid and exercises the sync routines directly.

### Initial acquisition on v0.6.1

One live start failed with unchanged transmitter settings. All 141 display
log samples showed 0% H-sync, including 139 on A1 at roughly -30 dB and
16 displayed frames/s. The daemon hash matched the rebased build. The
only dump was from an earlier session, so the cause remains unknown.

Subsequent live starts on stock v0.6.1 and the rebased build both reached
100% H-sync and about 59.9 fps. In a further weak-signal test on the
rebased build, the tester reported stable recovery and usable video at
a greater distance than before. Distance was not measured and the test
did not isolate the effect of the v0.6.1 receiver changes.

### Decoder replay on the two successful starts

Each run supplied a 12 MiB baseband capture at 15.36 MS/s. Replay each
capture through both decoders from a cold start with automatic standard
and level detection, HYBRID preset and 4096-sample input increments.
For the dropout test replace the middle third (~273 ms) with zeros, then
repeat with pseudorandom noise. Measure sample time to the first completed
field with at least 90% on-time horizontal sync, starting at sample zero
or at the end of the injected dropout.

| Capture | Cold start, both | Recovery, stock | Recovery, holdover |
| --- | ---: | ---: | ---: |
| Stock v0.6.1 | 54 ms | 42 ms | 25 ms |
| Rebased holdover | 46 ms | 34 ms | 17 ms |

Both dropout patterns gave the same times on these captures. All runs
ended at 100% H-sync. These measurements describe horizontal recovery
in the sample stream. They cannot establish vertical registration,
glass-to-glass latency or the cause of the failed live start.

## Clean-signal check on v0.6.2

Compared the dev package at `c265e63` with a release build of the rebased
decoder (NDK r26b). Both 50 s runs used the same N3, NTSC A1, QUAD4R,
HYBRID preset and dev renderer. Only the daemon and its checksums changed.
Each run produced 23 daemon reports and 23 renderer reports.

| Build | Median dec_us (range) | Daemon fps | Renderer fps (median) | rtdrop |
| --- | ---: | ---: | ---: | ---: |
| dev | 9172 (9086–9492) | 60 | 59.9 | 0 |
| dev + holdover | 9152 (9075–9511) | 60 | 59.9 | 0 |

All renderer reports showed 100% H-sync. Both runs reported zero late
fields, IQ drops and freezes. The range covers per-report decode averages,
so it cannot bound individual field times. This short pair showed no
obvious clean-signal regression. It did not measure optical latency or
repeat the weak-signal test on v0.6.2.

### Windows decoder checks

The holdover path uses its coherent-edge checks when recovering. The
normal tracker keeps the dev line observations and grid fit. With MinGW,
all 11 default-output picture quality cases match the existing hashes.

The audit hashes encode the original counters explicitly, with zero
padding and no replacement-grid test counter. Its quick run keeps 627
of 649 records identical. The remaining 22 records cover unmarked line
jumps (37.5 and 263 lines) and marked holes in NTSC and PAL. Holdover
changes which rows are concealed and how the decoder resumes after
those faults. NTSC gap37 emits one additional field. The other five
fault cases preserve field counts. The two captured BBD1 inputs still
pass the grid recovery checks.
