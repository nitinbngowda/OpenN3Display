<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# OpenN3Display — Engineering Playbook

> **Mandatory reading before any research, bugfix, architecture decision or release.** [AGENT_KT.md](AGENT_KT.md) says what is true about the hardware. This file says how we got things wrong, and the working rules that came out of it.
> Every rule below comes from an incident in this repository (v0.1.0 to v0.6.3 and `dev`, December 2026). If a rule looks excessive, read its incident first.

**Contents:** [1 Golden rule](#1-purpose--golden-rule-read-this-before-you-write-a-single-line) · [2 Thinking out of the box](#2-thinking-out-of-the-box--generating--picking-the-best-solution) · [3 Postmortems](#3-failure-mode-postmortems-hall-of-real-mistakes) · [4 Research protocol](#4-mandatory-research--problem-solving-protocol) · [5 Coding, testing, verification](#5-mandatory-coding-testing--verification-standards) · [6 Release gate](#6-pre-release-gate-checklist-100--before-any-tag) · [7 Known open gaps](#7-open-gaps-and-superseded-statements)

---

## 1. Purpose & Golden Rule ("Read This Before You Write a Single Line")

**Golden rule: prove the end state on raw evidence, and look wider before you dig deeper.**

Our expensive failures share one shape. We believed something, built on it, tested our own belief, saw green, and shipped. v0.6.3 went out with 1,420 passing tests and a default antenna mode that could not start on goggles where our own path alignment had worked.

Answer these five questions in writing, in the task notes or the PR, before the first edit:

| # | Question | If you cannot answer it |
|---|---|---|
| 1 | What exactly will the user see when this works, and which log field or measurement proves it? | You have no definition of done. Stop. |
| 2 | Which raw bytes, capture or log did I look at myself? | You are working from an assumption. Mark it `[ASSUMPTION]`. |
| 3 | What else would produce the same symptom or the same number? | You have a guess, not a diagnosis. |
| 4 | Did I check our own docs, the saved captures, the open PRs and the sister projects for a simpler answer? | You are about to repeat work. |
| 5 | Which environments does this touch that my bench is not in right now? | You are about to ship a regression for someone else. |

**Evidence labels.** Use them in docs, commits, PRs and release notes:

| Label | Means | Does not mean |
|---|---|---|
| `[LIVE]` | The full end state was observed on goggles, with date, channel, mode and tethered/untethered | One promising log line appeared |
| `[OFFLINE]` | Built, tested, or replayed from a real capture on a PC | It works on goggles |
| `[MODEL]` | A simulation or calculation says so | It was measured |
| `[ASSUMPTION]` | Nobody has checked | Probably true |

---

## 2. Thinking Out of the Box — Generating & Picking the Best Solution

Your first idea is usually shaped by the file you have open. The fix is often one layer down, on another core, or already in someone else's commit log. Step back on purpose, before the first edit:

1. Say the problem in one sentence **without naming a solution**: "colour drops out on a weak signal", not "tune the colour threshold".
2. Look at it through at least **three of the five lenses** (§2.1).
3. Write down **three different options**, compare them, pick one (§2.2).
4. While you work, watch for the **red flags** (§2.3). One is enough to stop.

This takes about 15 minutes on any design, performance or hard bugfix task. Skip it for typos and one-line fixes whose cause is proven.

### 2.1 The five lenses: reframe before you code

**Lens 1 — Let the hardware do it** (register, DMA, timing)
*Ask: can a setting, a DMA format or a clock make this problem disappear?*
- **Display path.** Instead of tuning the OMX tunnel, `n3_video0_rx` hands ION buffers straight to the `VIDEO0` plane. Latency went from 38–52 ms to 25–30 ms, with no `/vendor` writes.
- **Panel rate.** We wrote beam racing to live with a 60.00 Hz panel and a 59.94 Hz source. PR #57 set the panel itself to 59.94 Hz through its blanking, which removes the beat (contributor's result, not in `dev`, not reproduced by us; B1).
- **QUAD4R ring.** With all chains in one path mode the radio packs four antennas into 8 B a sample instead of 16 B: 122.88 MB/s, not 245.76. We had been refusing that format as a fault (A1; picture lock still open, §7).

**Lens 2 — Move the work** (other processor, core or memory)
*Ask: does this have to run here? Who else can reach the same data, and has time to spare?*
- **Zero hook bytes.** The AP hook once had 3 bytes free. `quad_path_align()` needs only a few register reads and writes, so it lives in the Linux daemon and uses the existing `CMD_R32`/`CMD_W32`.
- **Each core does what it is good at.** The 624 MHz CP combines four antennas in 27.5 cycles a sample (67.7 % load). The A55 does the IF filter and FM detection with NEON (B4).
- **Split a thread.** Demodulating on the USB reader's thread cost about 35 holes/s. A lock-free ring and a separate `iq_demod_main` took that to 0, and the reader's core from 85.5 % to 15–18 %.
- *Watch out:* moving work also moves the contention. `iq_demod_main` now shares Core 0 with a decode slice (G3), so redraw the core table.

**Lens 3 — Find the one-line bottleneck** (before any rewrite)
*Ask: which single number explains the slowdown, and which line sets it?*
- **One instruction.** `pld [r0, #128]` in the 10 MHz CP loop cut the load from about 90 % to 69.8 %. The filter was not touched (B2).
- **One threshold.** 8 strips looked too slow and were dropped. `parfor_dispatch` was running 30-row strips on two threads. Changing `45` to `24` gives them three. Checked offline; `exp_strips8` stays opt-in until it is benched again (B3). Since 2026-12-24 NTSC in Low Latency Mode uses 8 strips.
- *Watch out:* the line must predict the number. Two threads instead of three predicts up to 1.5×, and we measured 1.55×.

**Lens 4 — Reframe the maths or the data**
*Ask: am I measuring the right quantity, in the right format, against the right clock?*
- **Phase, not size.** Below about 12 dB the colour burst is no bigger than the noise, so no amplitude threshold works. Its phase still agrees from line to line. At 8 dB, fields in colour went from 0 % to 100 % (synthetic; a weak live signal is not tested).
- **Skip the conversion.** On the YUV path the decoder writes its rows straight to shared memory: 2 B a pixel instead of 4 for ARGB, with no ARGB round trip for the picture.
- **Time, not features.** Cold starts died, and turning off the DC tracker seemed to help. The useful question was "*when* does it die?" `first_tune_gate()` follows the radio's own clock, 5 of 5 untethered starts worked, and the tracker stays on (F1, §3.4).

**Lens 5 — Zoom out to prior art** (concepts, clean-room)
*Ask: who has already met this, and how is their design arranged so that it never comes up?*
- **Our own disk first.** The capture that settled A1 had been saved for three days.
- **Then the sister projects:** OpenDJI, analog-n3, AnalG3N, tinkerglass. `pld` in the CP loop follows an idea from analog-n3. Moving all chains to one path mode was public in tinkerglass before we designed our own recovery (B7).
- **Take the concept, leave the code.** AGPL (tinkerglass): facts and ideas only, always. GPL (AnalG3N, analog-n3): never into the closed-library programs. MIT (OpenDJI): keep the notice. Credit ideas in [REFERENCES.md](REFERENCES.md); full rules in §3.7.

### 2.2 Three distinct options, then a decision

Write three solutions that differ **in kind**. Three thresholds, three retry counts or three filter lengths are one option. A quick test: if all three edit the same function, or come from the same lens, you have one idea. "Change nothing" and "remove the feature" are valid entries.

Worked example, the untethered cold-boot failure (F1), filled in with what we know now:

| | A: turn the DC tracker off | B: more retries, longer sleeps | C: gate the first tune on the radio's clock |
|---|---|---|---|
| **Lens** | none (workaround) | none (workaround) | 4, reframe |
| **Expected gain** | None by mechanism: the failing step never uses the tracker | Luck: DJI's command returns every ~640 ms | The hold window never meets `phy_arg_1` |
| **Cost** | Dashed lines return (0.4 → 9.0 bad bands a field) | Slower start for everyone | Some daemon code, a short wait (174 ms in a logged start) |
| **Blast radius and safety** | Every session, every user | More radio resets | First tune only, no hook change |
| **Proof path** | None: a good start proves only that the timing moved | None: same | `radio_ms` in one start log shows the hold window clear of the command |
| **Verdict** | Hides the cause | Hides the cause | **Picked.** 5 of 5 starts over 2 power cycles |

How to pick:
1. **Safety first.** Strike anything that breaks [SAFETY.md](SAFETY.md) or cannot be undone, whatever it gains.
2. **Strike what does not touch the root cause.** If none is left, you have a research task (§4), not a coding task.
3. **Put a number on the gain,** measured or calculated, with its label from §1. "Should be faster" is not an entry.
4. **Prefer the option you can prove in one run.** Name the log field and its value before you build. An intermittent fault needs repeated runs on top (§5.2).
5. **Take the simplest one left.** Fewer moving parts beats clever. On a tie, take the one that is easier to undo.

Keep the table in the task notes or PR, with one line on why the others lost. The next person will have the same first idea.

### 2.3 Red flags: stop and zoom out

| Red flag | Where it got us | Ask this instead |
|---|---|---|
| **You are fighting a byte or cycle limit** | An hour of shaving Thumb-2 for a filter that belonged on the A55 (B4) | "Why does this have to run *here*?" → Lens 2 |
| **Your workaround turns off a good feature** (`no_dcfit`, QUAD, the 4R stub) | We nearly shipped `NO_DCFIT` for a timing race (§3.4) | "Does that feature even run before the failure? What else changes when it is off?" → Lens 4 |
| **One number has two causes that fit equally well** | 206,488.8 is 7.68 MSPS × 16 B and also 15.36 MSPS × 8 B (A1) | "Which independent fact pins one of the two?" → §4 step 3 |
| **You have tried the same approach twice** | Cold-boot retries 2 and 3 opened the slot at the same radio millisecond (F1) | "What did both attempts take for granted?" → drop that, list three new options |
| **Someone on the same chip gets better numbers** | Our CP loop near 90 %, a sister project's near 68 % (B2) | "What does their design *not* do that ours does?" → Lens 5 |

---

## 3. Failure-Mode Postmortems (Hall of Real Mistakes)

### 3.1 Assuming instead of measuring raw bytes and end state

**A1 — QUAD4R "half-rate cold start" that was never half rate (v0.6.2, v0.6.3; #62)**
- **Incident:** About 1 in 4 QUAD starts read a ring rate of `meas ≈ 206,500`. We wrote it up as "armed at 7.68 MSPS", then built a refusal (`0xe0000006`), two in-place retunes and a radio reset around it.
- **Assumed:** 7.68 MSPS × 16 B per sample.
- **True:** 15.36 MSPS × 8 B. The word counts bytes per 2^20 cycles at 624 MHz, so both give exactly 206,488.8. With uniform path modes the radio packs 4 × int8 I/Q into 8 B; the 16 B layout exists only with mixed modes. A capture on disk since 2026-12-19 already showed it: 976 samples per line at an 8 B stride, 488 at 16 B.
- **Guardrail:** A product of two unknowns is not a measurement of either. Pin one with an independent fact (here the NTSC line period, ~976 samples at 15.36 MSPS) before naming a cause.

**A2 — "Live-verified" from an intermediate log line (`bb9ccd0`, v0.6.3)**
- **Incident:** `quad_path_align()` was marked live-verified because the log said `[quad] aligned path modes 3->2 (mask=0xd, was m0..m3=3,2,3,3)` and the revert was clean. There was no VTX, and nobody checked what came next.
- **Assumed:** Aligned modes lead to a working QUAD stream.
- **True:** Alignment made the radio switch to the 8 B layout, which our 16 B hooks then refused, on every aligned start. Two units reproduced it (3 of 3 and 10 of 10). Fixed on `dev` in `ce58e11` and `af97fa1`.
- **Guardrail:** Only the end state counts: `ant_active=QUAD4R`, `site=5` count 0, `0xe0000006` count 0, frames advancing at the target rate, clean revert. A log line proves that its own `printf` ran.

**A3 — The ring format was decided three times without explaining the disagreement (v0.6.0 to v0.6.2)**
- **Incident:** §37.5 of the research notes recorded "full 16-bit, 16 B per sample". §37.6 corrected it to int8, 8 B. A later dump the same day showed a 16 B slot, and the code moved back to 16 B.
- **Assumed:** The newest dump is right and the older one was a mistake.
- **True:** Both dumps were right, for different path modes.
- **Guardrail:** When two raw observations disagree, stop. Find the variable that switches between them before changing code. Record the state of the whole system (modes, mask, config word, bandwidth) with every dump.

**A4 — A result too good to be true was celebrated (v0.6.0)**
- **Incident:** QUAD was announced with "+9 to +12 dB over DUAL", and later runs showed a +21 dB jump. The gain control then drove itself to index 0 and sync was lost.
- **Assumed:** Four antennas are simply that good.
- **True:** Going from two to four antennas gives about 3 dB. The rest came from reading int8 pairs as int16, which counts every Q byte 256 times.
- **Guardrail:** Work out the physical limit first. A gain above it is a bug report about your measurement.

**A5 — "Root causes 100% proven live", twelve minutes before they changed (v0.6.0 travelling lines)**
- **Incident:** Lines crossed the picture in every mode. The first answer blamed interference from waking the second RF chip plus filter CPU cost, because switching the 4-antenna stub off removed the lines.
- **Assumed:** Removing the trigger identifies the mechanism.
- **True:** 4-antenna mode doubles the radio's own buffers to `0x73277fff`, which overwrote our ring at `0x73240000`. A memory dump showed the clobbered 4 KiB blocks at once.
- **Guardrail:** A toggle shows where to look, not why. When a feature enlarges a neighbour's buffers, diff the memory map before anything else. Do not write "100% proven" without the mechanism on raw evidence.

**A6 — The fix that fixed nothing (dashed lines, 2026-12-15)**
- **Incident:** A hook change disabled the radio's 1 ms DC correction, with tests, docs and changelog written before any bench run.
- **Assumed:** A comment in our source described this exact effect, so it was the cause.
- **True:** Eight mixed-order A/B captures gave 0.75 % against 0.71 %: no difference. Raw I/Q captures then showed the real DC jumps, and the chord-fit tracker cut bad bands from 9.0 to 0.4 per field.
- **Guardrail:** Run the cheapest experiment that could refute the idea before building it. The daemon's debug command could flip that setting live, with no new hook.

### 3.2 Tunnel vision: reinventing instead of surveying

| ID | Incident | What we assumed | What was true | Guardrail |
|---|---|---|---|---|
| **B1** | **60.00 vs 59.94 Hz panel beat.** An overnight run read the panel timing block (`148500 … 2200 … 1125`), then built beam racing (`exp_race`) to live with the beat. | The panel clock is fixed. | It is writable. An outside contributor (PR #57) retuned blanking to 2145 × 1155 = 59.94006 Hz and reported median queue wait falling from 7.81 to 2.86 ms. Our own AGENT_KT §4 already pointed to the timing-detail route. | Ask "can the hardware simply be set to the right value?" before writing software to compensate. Try the layer below first. |
| **B2** | **Missing `pld` at 10 MHz.** The CP load sat near 90 % and shaped our design limits. | The loop was as fast as the core allows. | A sister project ran the same job near 68 %. Prefetching (`pld`), which we already used in the 20 MHz loop, brought ours to 69.8 % (v0.4.1). | When an optimisation works in one loop, check every sibling loop the same day. Compare against a sister project before declaring a hardware limit. |
| **B3** | **8 strips rejected (bench W3/W4).** `dec_us` went from 8.4 to 13 ms. | "Per-strip overhead." Nobody profiled it. | `parfor_dispatch` woke the second helper only from 45 rows, so 30-row strips ran on two threads instead of three. Predicted ratio 1.5, measured 1.55. | A rejected experiment needs a cause that predicts the number. Otherwise record it as "rejected, cause unknown", not as a dead end. |
| **B4** | **An hour of shaving Thumb-2 instructions** to fit an IF filter into the CP's cycle budget. | The filter has to live on the CP because demodulation does. | Let the CP combine antennas and send I/Q; the A55 filters and demodulates with NEON. The split came from looking at how a sister project was arranged. | After 30 minutes against a hard budget, question the placement, not the instruction count. |
| **B5** | **4-antenna reception "ruled out on N3"** (§36.2), then "confirmed impossible" (§37). | Our scan showed dead scores on RX0/RX1. | The scores came from our own hard-coded `npairs = 1u`. All four chains had valid calibration data. It shipped days later. | "Impossible" needs evidence from the hardware, not from a code path that never asks it. |
| **B6** | **Path modes `4,4,4,4` before the first tune (#62).** | The table is filled at boot, because it was on our bench unit. | Some units fill it only after the first 10 MHz tune. The align step judged "nothing to do" and QUAD fell back to DUAL. Fixed by one re-check after the tune (`56b3317`), not yet seen on such a unit. | Treat "unset" as its own state, never as "fine". One unit is one sample. |
| **B7** | **Path alignment and pre-arm** took us several rounds (`exp_pa_prearm`, the DUAL heal, then QUAD). | Mixed path modes were a quirk to recover from after the fact. | The idea of moving all chains to one mode was already public in a sister project (credited in [REFERENCES.md](REFERENCES.md)). | Read sister projects' recent commits before designing a recovery path. |
| **B8** | **20 MHz "clean at 60 fps"** while every picture had dark herring-bone bands. | Good counters mean a good picture. | The loop dropped every other sample and ran without a DC fit. The owner saw it in a screenshot. | Look at the picture. Save an SHM3 capture for each mode and actually open it. |

**Common cause:** each time we optimised inside the frame we started with. The owner's summary is fair: when we checked other people's repositories we often found the easier solution.

### 3.3 Mocking our own wrong assumptions in unit tests

**C1 — 1,420 green tests, broken on every aligned start (v0.6.3)**
- **Incident:** `tests/test_iq_mrc.py` fed the rate check and the combiner a synthetic 16 B ring.
- **Assumed:** The test exercised the hardware format.
- **True:** Code and test shared one wrong belief, so the suite could only confirm it. No test used the real capture we had on disk.
- **Guardrail:** At least one test per hardware format must come from real captured bytes, or from numbers with a dated live source. If neither exists, mark the fixture `[ASSUMPTION]` and add a pending item to AGENT_KT §7.2.

**C2 — Green on Windows, red on Linux CI (v0.5.0)**
- **Incident:** The tag was pushed before CI finished. `test_native_replay[cvbs]` hit its 90 s limit under ASan/UBSan, and golden hashes differed on glibc.
- **Assumed:** A local Windows pass predicts CI.
- **True:** Sanitizers make that suite take 100 to 120 s (limit now 300 s, `19cb864`). UCRT and glibc `libm` differ in the last bit, which changes a byte-exact hash (`84726a2`).
- **Guardrail:** Tag only after the Linux sanitizer job is green on that exact commit. Never pin a hash of floating-point output across C libraries: compare against `main` built on the same host.

**C3 — Tests that ran the wrong copy, or none**

| Incident | What hid it | Guardrail |
|---|---|---|
| The 5D joystick stayed dead after two "fixed" builds (2026-12-14); the third worked. One cause: the launcher looked for the process `n3_analog_disp`, but menu sessions run `/vendor/odji_n3_analog_disp` (the last one was E6). | Bench tests started over ADB, which runs the `/data` copy, whose name matched. | Test through the user's entry point (**Settings > Analog**), not only the developer's. Track processes by PID file. |
| A new daemon was "tested" while the old one ran: a wrong file name was pushed, or a session was already active. | Nobody compared hashes on the device. | Hash the file on the goggles and confirm the start time of the running process before trusting a result. |
| `/vendor` and `/data` held different builds. | Each path worked by itself. | Check `analog.stamp` on both sides. A skew warning invalidates the run. |
| 14 tests in `test_radio_halt.py` failed after a change elsewhere. | The extracted C harness lacked a new include. | A harness that compiles real source must be run after every change to that source. Run the full suite, not the nearest file. |
| A packaging test passed only where a sibling OpenDJI checkout existed. | The developer PC had it, CI did not. | Tests may not depend on files outside the repository. |

### 3.4 Shipping with unverified hardware states or packaging gaps

| ID | Release | Assumed | True | Guardrail |
|---|---|---|---|---|
| **D1** | **v0.6.3**: aligned QUAD4R refused at start | An alignment log line plus green tests is enough | See A1, A2 and C1 | A default mode needs a locked-picture run on the release binaries, or it does not become the default |
| **D2** | **v0.6.0**: QUAD made default after one close-range run; soak without VTX (`hsync=0%`) | 60 s without errors is a soak | Lines in all modes within hours. v0.6.1 followed the same day | New defaults need 10 minutes with a **locked picture**, every selectable mode, plus a mode change in each direction |
| **D3** | **v0.6.0 to v0.6.1**: `chroma_smooth=1` stayed saved after the default went back to off | Changing a default changes it for everyone | Saved settings win. `ANALOG_CONF_VERSION` had to be bumped | Test every default change as an **upgrade** with an old `analog.conf`. The saved slow `Quality` preset was the same trap |
| **D4** | **v0.6.2**: "all four modes at 60 fps" | A short bench matrix represents use | A user reported stutter, noise and delay. We then measured 43–55 fps, `lat_us` 26–40 ms and `rtdrop=13` in the default mode | Report p95 and worst case over minutes, with recorder, menu and HUD in use, not one good window |
| **D5** | **v0.4.0**: app would not open at 125–149 % display scaling (#10, #11) | It opens here, so it opens | A rounding error cut an icon one pixel outside its sheet | Open the window at the nine scalings from 100 to 300 % |
| **D6** | **v0.4.0**: stuck on "Starting the receiver" | Radio setup succeeds or the daemon exits | One failed setup set `cur_mode=0` and the daemon idled forever | Every wait needs a limit, a message and a way out. Test the first-failure path |
| **D7** | **v0.4.0, v0.4.1**: no start without a cable (#14, #15, #16) | Tethered starts cover all starts | See F1. The v0.4.1 changelog even listed "a start after a power-on" as untested, and it shipped anyway | An untested item on the user's main path blocks the release. A disclaimer does not make it safe |
| **D8** | **v0.6.1**: `vendor_push.py not found` on Update (#43) | The build succeeded, so the ZIP is complete | The workflow never checked out OpenDJI, the script printed a `Note:` and exited 0, and only the ZIP's existence was checked | Missing content is an error. `-StrictRelease` and the 15-file gate in `release.yml` stay on. Extend the list with each new runtime file |
| **D9** | **Third-party tools in the ZIP**: early packages took whichever `ffmpeg.exe` was on the build PC, without its licence files | A tool that runs is a tool we may ship | Licence, version and source reference must travel with the binary (enforced since v0.4.1). The FFmpeg download is still unpinned (§7) | Pin the SHA-256 and check the licence files inside the finished ZIP |
| **D10** | **v0.6.0**: "NVENC fixed for older GPUs" | Negotiating the API version covers them | Tested only on an RTX 5050. The changelog said so, which was the right call | Write "still to be verified by reporters on …" when that is the truth |

**The `NO_DCFIT` red herring (part of D7).** A user reported that turning the DC tracker off "fixes it completely", and a PR baked that in. We first agreed. The code then showed that the failing step never sends the tracker flag: the radio had stopped before the first stream request. An unconnected USB-C cable or `sleep 2` "fixed" it just as well, because all of them only moved the timing. **Guardrail:** check that the suspected code runs before the failure. A workaround that works by shifting time points to a race, not to the thing it switches off.

### 3.5 Hardware, radio and OS: safety and hidden coupling

| ID | Incident | What was true | Rule |
|---|---|---|---|
| **E1** | First guarded-mode test (2026-12-13): the daemon reset Sparrow2 after `site=5` while `dji_glasses` was bound, and the goggles rebooted (`ddr_trace_0`, `SW AP Panic`) | DJI's stack reacts to the radio dropping off USB | UI down before any radio reset, in **every** path, including fallbacks and `fail_and_revert`. Bring it back only when `frames=` advances |
| **E2** | The installer started two `dji_glasses` | They fought over plane 5 | Exactly one instance: `0x1c00` count is 1 before and after |
| **E3** | About half of all starts looped on `site=5`, up to 3 minutes; the automatic reset-and-retry had been hiding it | `0x73029db0` was re-applied after a retune to the *same* channel, landed mid slot switch, and froze L1C's `0xc001` consumer | Re-hold only straight after a real switch (`ms>0`). Never release or re-hold "to be safe" |
| **E4** | Four stored reboots after stopping Analog | Each came 0.09–0.41 s after our launcher started `sys_perf_log` again. Pausing it had gained nothing measurable | Leave `sys_perf_log` running. Do not pause a vendor service without a measured gain |
| **E5** | Menu slow after a cold boot, with stacked waits | `GLASSES_SETTLE_SEC=15` overlapped a fixed `sleep 10` in `persist.sh`. The settle now counts from the UI's real start (42.8 → about 26 s) | Anchor waits to an event, not to "now". Before shortening one, find out what it protects (driver teardown after the UI's start) |
| **E6** | Joystick input missing after the UI came back | `omc_keys` (`event3`) is a virtual device that `dji_glasses` recreates on every start. Only `event0` is physical | Reopen `event1`–`event3` on attach and retry missing nodes |
| **E7** | PC Stop reported success or false errors for menu sessions | `su` can neither see nor signal `start_dji_system` processes, so `kill -0` fails for live ones | Use the `menu_session` marker, and ask the session to end itself. "Permission denied" means alive |
| **E8** | Recording failed after an update, although the card was fine | A session started from the PC runs as `su`, which may not open the SD card. The USB cable also hands the card to the PC | Test recording untethered after a restart |
| **E9** | The app could reconfigure a phone or a USB dock | The adapter was matched on a description like `RNDIS` or `DJI` | Match the USB vendor ID (`VID_2CA3`) only. Never change a device you matched by text |
| **E10** | In-app update blocked by a locked folder | Our bundled `adb.exe` server was still running from it | Stop our own server before the swap. Leave other installations of adb alone |
| **E11** | PC picture frozen with `max_queued=1` | `VIDEO0` returns a surface only when the next one replaces it, so one is never enough | 0 (no cap) or at least 2, refused at the setting and in the receiver |
| **E12** | The fan runs at half speed right from power-on, and our software was suspected | Stock `/system/etc/dji.json` sets 50 % up to 65 °C, then 80 % and 100 % | Look up stock behaviour before explaining it. We never touch the fan |
| **E13** | `0x09a4` in the radio log was suspected of stopping the stream | DJI's stock software sends it in every session | Diff a failing log against a **passing stock** log before blaming a line |
| **E14** | Taking the radio from 4 chains back to 2, or changing `bw`, mid-session stopped L1C | Some transitions are only safe at start | Choose `bw` at start only, and keep the 4-chain state latched (`g_l1c_4r`) for the session |
| **E15** | A fix variant looked broken: no video | The VTX was off. Bench VTXs have also run flat and burned out | Confirm the VTX first (`rssi`, `hsync`). Use 25 mW or pit mode and a fan |

**F1 — Retrying at the same instant (cold boot, #14/#15/#16; fixed in v0.5.0)**
- **Incident:** Untethered starts failed three times in a row, every time.
- **Assumed:** Three attempts give three chances.
- **True:** DJI's own `phy_arg_1` command arrives about every 640 ms. Our first tune held the slot open for 0.5 to 1.0 s, and retries 2 and 3 opened it at the same radio millisecond (about 1.99 s, with the command due at 2.032 s).
- **Guardrail:** Two actors on one resource need a shared clock and a gap, not more retries. `first_tune_gate()` waits on the radio's clock, makes one hop, and uses a different gap for each setup. Verified in 5 of 5 untethered starts over 2 power cycles.

**F2 — Parallel sessions on one checkout**
- **Incident:** One session replaced the end of `ANALOG_RESEARCH.md` and deleted another session's section 26. A cross-session message arrived too late.
- **Guardrail:** Re-read a shared file right before editing it. Append or edit narrowly, never "replace to end of file". One owner for the goggles at a time, and never stage files you did not change.

### 3.6 Performance and measurement traps

| ID | Trap | Reality | Rule |
|---|---|---|---|
| **G1** | `lat_us` looked fine, so the pipeline was fine | It starts when the field's last samples reach the decoder side, so I/Q waiting in the demodulator's ring is not in it | Read `iqpk_kb`, `m7lag_us`, `lat_us` and `restage=` together. Final proof is a 240 fps camera |
| **G2** | "`exp_race` gives 0 ms" from a 40–50 ms result both on and off | The 240 fps test did not record `race=` or `race_late=`, so nobody knows how often it engaged. Any receiver overlay strip (REC pill, banner) also disables it for the following frame, silently (`strip_on`) | An A/B is void unless a counter proves the B path ran. Log the reasons for *not* engaging |
| **G3** | Moving `iq_demod_main` (FIFO 38) to Core 0 fixed one stall and made another | USB (45) and demod (38) now preempt the FIFO 30 decode helpers there (mask `7u`) | Redraw the whole core/priority table for every thread move |
| **G4** | "Pin the helpers to Cores 1–2 (`6u`), then" | Three FIFO threads on two cores: `dec_us` 7.5 → 45.5 ms, measured long before (§11.5) | Search our own notes for the number first. `exp_dec_cores12` splits two ways for this reason |
| **G5** | Decoder timings compared across pictures | B/W, colour and snow run different code. Live logs show about 6.4 ms in FAST B/W and over 8 ms in colour | Compare the same source with the mode **forced** on both sides, and log the active mode (`clr=`, `vm=`) |
| **G6** | Benches at −30 to −38 dB only | A biased reference weight cost an estimated 1.25 to 4 dB at weak signal, invisible at close range. ADAPTIVE took noise for motion | Test strong, medium and near-threshold signal. State the level with each result |
| **G7** | NTSC only | The streak filter could erase moving 2–3 row bars in PAL. PAL fields also carry 20 % more rows | Run the PAL suite, and say "PAL not tested on goggles" until it is |
| **G8** | Builds compared across radio bring-ups | Start quality varies more than most changes | A/B inside one bring-up, in mixed order (AGENT_KT §4) |
| **G9** | A saturated consumer blamed for its own time | 13.9 ms "filter cost" was queue backlog. `scale_us` of 16–22 ms was a starved helper (normally 1.2 ms) | High wall time on a preemptible thread means "waiting" until CPU time says otherwise |
| **G10** | PC latency from software timestamps | They were off by about 250 ms. The camera was right | No latency claim without glass-to-glass footage ([CONTRIBUTING.md](../CONTRIBUTING.md)) |
| **G11** | Search ended on B8 instead of A1 | Offset readings mean nothing when tuned at or above the transmitter, and the VTX drifted 1 MHz in an evening | Know the range in which a metric is valid before using it to decide |

### 3.7 Licensing and clean-room boundaries

- **AGPL-3.0 projects (tinkerglass, OpenG3, toolya and the others in [REFERENCES.md](REFERENCES.md)) are concept only.** Read them to learn that something is possible. Write down the idea and the hardware fact, close the source, implement from your own notes and measurements, and credit the idea in `REFERENCES.md`. Never copy, translate or closely paraphrase their code.
- **A GPL project can carry AGPL-like code.** One function in a GPL sister project closely matched an AGPL original, so we took only the addresses and wrote our own. Check where the code came from, not only the licence file.
- **Our three licences:** GPL-3.0-or-later for our code and everything descended from AnalG3N. MIT only for files from OpenDJI and djAI, with their notices. OFL-1.1 for the Barlow font.
- **Closed-library programs stay clean.** Never include a file descended from AnalG3N in `n3_analog_disp.c`, `mod_n3_menu.c`, `n3_video0_rx.c` or `n3_dxgi_nvenc.cpp`. The linking permission covers only our own code.
- **Incident:** `n3_scale_yuv.h` carried an MIT label although it descended from GPL code. It was rewritten from a specification.
- **Gate:** `tests/test_licenses.py` checks SPDX headers, includes and packaged licence texts. It does **not** read Markdown or judge origin; that is on you.

---

## 4. Mandatory Research & Problem-Solving Protocol

Do the steps in order. For a small fix they take minutes. Skipping them cost us releases.

### Step 1 — Define the end state and its proof
- Write one sentence in the user's terms: *"Cold boot, no cable, press Start Analog: locked colour picture in QUAD4R within 30 s, and it stays."*
- List the fields that prove it and their values (§5.2). Include the exit: `STOCK_DIGITAL`.
- Write down what result would prove you wrong.

### Step 2 — Zoom out before going in
Spend this time before writing code, with the lenses from §2.1. Record what you found, including "nothing". The options table (§2.2) comes after step 3, once you know the cause.
1. **Our own record:** search `ANALOG_RESEARCH.md`, `AGENT_KT.md` §4, `docs/audit/`, `docs/overnight/`, the closed issues and `git log -S`. We have recommended experiments that were already done on our own goggles.
2. **Captures on disk:** `build/bench/`, `build/overnight/` and saved SHM3 frames. The A1 answer sat in one for three days.
3. **Sister projects and open PRs:** recent commits, and their dead-end lists. Ask "how do they avoid having this problem?", not "do they have our fix?".
4. **The layer below:** can a register, timing value or schedule remove the problem? Order of preference: correct hardware setting → correct placement → simple software change → workaround. A workaround needs a written reason why the first three fail.
5. **Stock behaviour:** what does DJI's software do at this moment? Compare with a passing stock log.

### Step 3 — List rival explanations and separate them
- Write at least **two** other causes for the same symptom, then the cheapest observation that tells them apart.

| Symptom | Tempting explanation | Rival that was true | Separating test |
|---|---|---|---|
| `meas = 206,5xx` | 16 B × 7.68 MSPS | 8 B × 15.36 MSPS | Line period at each stride |
| +21 dB RSSI | Better reception | int8 read as int16 | Hex dump, and the ~3 dB limit |
| Slow with 8 strips | Per-strip overhead | One thread fewer | Count helpers per call |
| Starts when a cable is plugged in | Power or USB role | Shifted timing | `sleep 2` does the same |
| No effect from a flag | The idea is wrong | The path never ran | An engagement counter |
| No picture after a change | The change is broken | VTX off or drifted | `rssi` and a known-good build |

- Do the arithmetic. If a hypothesis predicts a ratio, compare it with the measured ratio.
- If someone else's diagnosis or workaround is on the table, test it like your own. Neither accept nor dismiss it on tone.

### Step 4 — Check every affected environment
Tick each row as *tested*, *not affected because …*, or *not tested*. "Not tested" goes into AGENT_KT §7.2 and the release notes.

| Dimension | Values |
|---|---|
| Start | Tethered from the PC · **untethered cold boot from Settings > Analog** · second start in one boot · straight after an O4 link |
| Execution route | `/data/dji/analog` as `su` · `/vendor/odji_*` as `start_dji_system` / `dji_services` |
| Video | NTSC · PAL · colour · B/W · very bright picture |
| Signal | Strong · medium · near threshold · none · VTX switched on late or off mid-session |
| Radio | QUAD4R · DUAL · AUTO at 10 MHz · AUTO at 20 MHz · mode change and channel hop |
| `PA_TABLE` at boot | Uniform `2,2,2,2` / `3,3,3,3` · mixed · unset `4,4,4,4` |
| Load | Menu open · HUD and REC strip · MP4 and AVI recording · replay |
| Install | Fresh · **upgrade with an old `analog.conf`** · interrupted · mixed `/vendor` and `/data` builds |
| Windows | 100 to 300 % scaling · other adb devices · phone tethering · NVIDIA generations, AMD, Intel, hybrid |
| CI | Windows (UCRT, four Python versions) · Linux (glibc, ASan + UBSan) |

### Step 5 — Run the smallest experiment that can fail
- Use live debug commands and flag files before building a new binary. Change one thing per run.
- Record binary hashes, channel, level, mode, tether state and time with each result.
- Take the baseline **in the same bring-up**, and return to it at the end.

### Step 6 — Write the result down, including a negative one
- State what was seen, then what you conclude, with a label from §1. Give a rejected idea its cause or "cause unknown".
- When a finding overturns an older note, edit the older note with a pointer. A correction that lives only in a newer section gets missed.

**Stop and re-frame** on any red flag from §2.3, and also when you are adding a recovery for something you cannot explain, two measurements disagree, or the numbers beat physics.

---

## 5. Mandatory Coding, Testing & Verification Standards

### 5.1 What "offline-verified" means
All of these, on the final tree:
- [ ] `.\.venv\Scripts\python.exe -m pytest -v tests` passes in full. Quote the counts, and name any skips.
- [ ] The new regression test **fails on the old code** and passes on the new.
- [ ] Changed binaries are rebuilt by their script, with matching `SHA256SUMS.txt` and `analog.stamp`.
- [ ] Every hardware fact the change relies on cites a dated live source, or is marked `[ASSUMPTION]`.

Write "offline only" and mean it. If a command could not be run, say which one and why.

### 5.2 What "live-verified" means
**Never** claim it from an intermediate log line. For Analog, one run on the exact release binaries must show all of this:

| Check | Required |
|---|---|
| Files | Hashes on the goggles match `SHA256SUMS.txt`; `analog.stamp` equal in `/data` and `/vendor`; the running process is the new one |
| Mode | `ant_active=` shows the intended mode (`QUAD4R`), with no `falling back` line |
| Radio | `site=5` 0, `0xe0000006` 0, no extra Sparrow2 resets, `0xc001` produced == consumed |
| Stream | 60.0 fps NTSC (50.0 PAL) for 10 minutes or more |
| Lock | VTX on, `hsync` ≥ 98 %, colour on. **Snow is not a lock** |
| Loss | No growth in `holes=`, `iqdrop=`, `rtdrop=` or `freezes=` after start-up |
| Timing | `dec_us` under the 10.5 ms ceiling, `lat_us` p50/p95, `restage=` about 0, `iqpk_kb` steady |
| Picture | SHM3 capture opened and looked at, plus a look through the goggles |
| Exit | `STOCK_DIGITAL`: `/vendor` `ro`, `dji_glasses` running, `0x1c00` = 1, `dji_gfsk_agent`, `sys_perf_log` and `dji_media_server` running, test clips and `exp_*` files removed |

- If only part of this was seen, name the part: *"live, no VTX: QUAD4R stream starts, 337 snow frames in 16 s, 0 refusals; picture lock not tested"*. That sentence is worth more than a tick.
- State the number of runs. An intermittent fault needs enough of them: at a 25 % failure rate, 5 clean starts still happen by luck about 1 time in 4 (0.75^5 = 0.24), 10 about 1 in 18.
- Latency claims need 240 fps footage. PC streaming also needs a dropped and resumed link, and the DJI UI back with its menu.

### 5.3 Unit-test rules
1. **Test the code that ships.** Compile the real C or extract it verbatim, as `test_iq_mrc.py`, `test_radio_halt.py` and `test_parfor_plan.py` do. A re-implementation in the test proves nothing about the product.
2. **Break the shared assumption.** Take fixtures from real captures or independent maths. If you typed the same constant into code and test, the test is an echo.
3. **Mark assumptions** in the fixture: `/* [ASSUMPTION] 16 B slot, not seen in a raw dump with uniform modes */`.
4. **Cover the bad paths:** failure on the first try, timeout, late reply, old hook with new daemon, `/vendor` and `/data` skew, unset values, wrong standard, truncated file.
5. **Test the seams.** Our worst faults sat between correct parts: align → format → rate check, scan → search, updater → adb.
6. **Model the other actor.** `test_radio_halt.py` simulates DJI's `phy_arg_1` schedule across all slot phases. That is what a timing fix needs.
7. **Golden hashes** move only on purpose, with the reason in the commit. Never update one to get green.
8. **No outside help:** no real adb, network, sibling checkout or PATH tool. `tests/conftest.py` blocks adb and permission prompts.

### 5.4 Prebuilt binaries and radio hooks
- **Budgets:** AP hook 24,576 B (24,553 used on `dev`), CP hook 6,912 B (6,904 used). Know the size before you design; assume there is no room.
- **AP and CP hooks are one unit.** When the ring format, a CP op or a capability changes, build, install and ship both, and rebuild the daemon with them. From PowerShell: `./device/analog-sdr/build_hooks.ps1 -Install s2_ap_hook, s2_cp_hook_n3` (`powershell -File` cannot pass the list).
- **Negotiate, never assume.** New behaviour needs an `ODJI_CAP_*` bit or CP caps word, and a tested fallback for a hook without it. An old hook that receives the DC-fit flag damages V-sync.
- **Manifests:** rebuild through `build_userspace.ps1`. `SHA256SUMS.txt` and every device `.sh` are LF only. `analog.stamp` changes together with the binaries.
- **Real-time code:** no spinning in a FIFO thread, no log or file writes on video or USB threads, and an RT budget for every new FIFO thread.
- **Flags:** risky work ships off by default behind a flag file, with a counter that shows it running. Remove the flag when the question is answered.

### 5.5 Pending hardware tests
- [AGENT_KT.md](AGENT_KT.md) §7.2 is the only list. Merging code that has not met §5.2 **requires** an entry with exact pass values.
- Tick an item only when its end state was seen. If a later finding invalidates a tick, untick it and say why.
- Read the list before starting a hardware session and before every release.

### 5.6 Reporting
- Lead with what is **not** proven. Avoid "100 %", "solved" and "root cause" until the mechanism is on raw evidence.
- When you were wrong, say so plainly, and add the case to §3 of this file.
- Commits, code and docs carry no tool or model names and no generated-by trailers. Do not commit personal paths, serial numbers, keys or user logs.

---

## 6. Pre-Release Gate Checklist (100 % before any tag)

A tag starts `release.yml`, which builds, signs and **publishes** without another question. Everything below comes first, on the exact commit to be tagged. An open box means no stable tag: finish it, make the feature opt-in, or publish a pre-release that says what is missing.

**A. Hardware end state** (release binaries, §5.2 table complete)
- [ ] Default mode, 10 minutes or more with a locked picture: `ant_active=QUAD4R`, 60.0 fps, `site=5` 0.
- [ ] Every other selectable mode (DUAL, AUTO, AUTO at 20 MHz): 2 minutes each, with a saved frame.
- [ ] **Untethered cold boot**, cable out, from **Settings > Analog**: at least 5 starts over at least 2 power cycles.
- [ ] Channel hop, channel search with the VTX on, VTX off and on again.
- [ ] Recording to SD card untethered, then replay. PC streaming start, stop, and return of the DJI UI with its menu.
- [ ] Weak signal checked, or listed as not tested. The same for PAL.
- [ ] Upgrade from the previous release with its saved `analog.conf`. Uninstall returns to stock.
- [ ] Goggles left in `STOCK_DIGITAL`.
- [ ] AGENT_KT §7.2 reviewed: no open item touches a default path of this release.

**B. Tests and CI**
- [ ] Full local suite passes.
- [ ] `ci.yml` is green **on this commit**, all jobs: Linux C suites (ASan + UBSan), manifests, Windows Python matrix, native sender, Windows package. `release.yml` does not wait for it, so check by hand.
- [ ] No skipped test hides a changed area (`-rs` output read).

**C. Package**
- [ ] `.\build_exe.ps1 -Portable -StrictRelease` succeeds locally. `ci.yml` does not build the Portable ZIP, so a gap would otherwise first show at tag time.
- [ ] ZIP opened and listed: app, `FILES.sha256`, `ffmpeg.exe`, `adb.exe` with DLLs, sender, Zadig, all analog binaries, `source/`.
- [ ] OpenDJI bundled at the pinned commit: `opendji/tools/root/vendor_push.py` and `tools/duml/`.
- [ ] Licence texts present: `LICENSE`, `LICENSE-MIT`, `THIRD_PARTY_NOTICES.md`, Barlow OFL, FFmpeg licence and version, adb notice.
- [ ] **Install, Update and Repair run from the unpacked ZIP** in a clean folder without a repository or OpenDJI checkout nearby.
- [ ] App opens at 100, 125, 150 and 200 % scaling at least, and at all nine if the UI changed.

**D. Version and update**
- [ ] `__version__`, `pyproject.toml`, changelog and tag agree. Hook sizes and defaults in `CLAUDE.md` and `AGENT_KT.md` are current.
- [ ] A changed default has a config version bump or a tested migration.
- [ ] After publishing: download the assets again, check the ZIPs against `SHA256SUMS.txt` and the `.sig` against the public key in the app.
- [ ] Update from the previous version **inside the app** (**Check for updates**): signature accepted, folder swapped, new window opens, rollback copy kept.

**E. Honest release notes**
- [ ] Generated notes replaced by hand-written ones.
- [ ] Each claim is labelled live, offline or model, with conditions (channel, level, NTSC/PAL, tethered or not).
- [ ] A **"Not tested on goggles"** section lists every open row from §4 step 4.
- [ ] Fixes for faults we could not reproduce say "to be confirmed by the reporter". Those issues stay open until then.
- [ ] Known faults in the release and their opt-out flags are listed.

**If a release turns out broken:** mark it as a pre-release at once so the updater stops offering it, tell users which version or flag to use, fix the cause and the gate that missed it, and add the case to §3.

---

## 7. Open Gaps and Superseded Statements

Checked on 2026-12-22 at `af97fa1`. Remove an entry when it is closed.

| Item | State |
|---|---|
| 8 B QUAD4R (`ce58e11`, `af97fa1`) | On `dev`, not in a release. Live without VTX only. Open: 60 fps picture lock with a VTX, and a unit that boots `4,4,4,4` (AGENT_KT §7.2 item 6) |
| "QUAD cold start armed at 7.68 MSPS" (ANALOG_RESEARCH §39.3, AGENT_KT §3 `site=5` row, changelog 0.6.2) | **Superseded** by A1: it was 15.36 MSPS × 8 B |
| `quad_path_align()` "LIVE-VERIFIED" (AGENT_KT §7.2 item 3) | True for the alignment itself, not for the QUAD stream (A2) |
| `release.yml` runs independently of `ci.yml` | A red sanitizer job does not stop a publish. Check by hand (§6 B) |
| FFmpeg in `release.yml` | Downloaded from a "latest release" URL without a pinned SHA-256. Zadig and OpenDJI are pinned |
| Portable ZIP content check | Runs only in `release.yml`, at tag time |
| `exp_race` | Never measured with its counters recorded. "0 ms gain" is unproven either way (G2) |
