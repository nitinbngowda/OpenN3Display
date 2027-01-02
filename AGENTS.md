<!-- SPDX-License-Identifier: GPL-3.0-or-later -->
# OpenN3Display — Agent Working Rules

> **Four rules before all others:**
> 1. **Try to break your own verdict, plan or fix with real runs before you show it.** Run every counterexample that your sources name, and the weak or faint case.
> 2. **Test the idea as its author described it.** A better number must be better for the reason you claim. Label an opinion as an opinion.
> 3. **Say first what is not proven.**
> 4. **Never bypass a hook.** If one blocks you, stop and tell the user. Start sessions in the root of the repository: from a subfolder no hook loads.

Read these three files before starting any research, bugfix, plan, or release:
1. [docs/ENGINEERING_PLAYBOOK.md](docs/ENGINEERING_PLAYBOOK.md) — Golden rule, postmortems, research protocol, verification & release gates.
2. [CLAUDE.md](CLAUDE.md) — Safety invariants, codebase map, N3 platform rules, and PowerShell/build commands.
3. [docs/AGENT_KT.md](docs/AGENT_KT.md) — Verified N3 address map, negative-result traps, and open hardware tests.

## Mandatory Design & Verification Rules (Every Task)

1. **Think from first principles and established engineering — never band-aid:**
   - Before writing a workaround, step back and ask: *"What is the real physical, OS, or mathematical root cause? We are not the first engineers to hit this — how do RF/DSP, Linux systems, or embedded engineering already solve this properly?"*
   - Real examples from this repo: on #83, rejecting a daemon band-aid that dropped two antennas and instead using standard adaptive beamforming (Tracked LS-CMA + orthogonal deflation); on #81, reading the kernel log (`rt_throttle send signal:37`) and handling Linux `force_sig` properly instead of masking crashes with blind resets.
   - Only use a temporary mitigation when a hardware or ROM limit genuinely blocks the root fix — and label it clearly as a temporary limit.

2. **No symptom patches — start from the invariant across the whole system:**
   - Before proposing or coding a fix, list **every producer**, **every consumer** (both goggles binaries/scripts *and* the PC app in `src/openn3display/`), and the **exact invariant** that must never be violated (for example: *never report `Saved` on either the goggles or the PC app unless a verified clip was explicitly confirmed saved*).
   - Never narrow a fix to only the single example from a bug report or review while leaving sibling states, alternate consumers, or follow-up transitions broken.

3. **Mandatory executable self-red-team — on EVERY round of fixes:**
   - Before presenting a plan or claiming a fix is ready, run an adversarial pass trying to **break your own code** with hostile inputs and fault injection:
     - **Execute, don't just read:** A read-only diff review is never final sign-off. Compile and run hostile fault-injection probes against the real production C, Python, and shell code (injected `EIO`/`EACCES` on metadata/file ops, simulated failed `mv`/writes, real Git Bash shell execution).
     - **Attack second-round fixes too:** Every fix written in response to a review or red-team introduces new edge cases. Never send a follow-up fix straight to existing unit tests without fault-injecting the new code as well.
     - **Audit every sibling transition:** When hardening one transition of a state variable or protocol (e.g., retrying a failed `rx_state=watched` write), immediately check every other transition of that same mechanism (e.g., `restarting`, `stopped`) and apply the same recovery invariant.
     - **Audit the tests themselves:** Ensure every test asserts the **intended invariant**, not an artifact of old or inconsistent mocks.

4. **Real artifacts, end-to-end handoffs & cross-parser parity (never ship paper-only or isolated-mock checks):**
   - **Real artifacts over fake mocks:** When validating containers, codecs, or binary formats, never rely solely on hand-crafted synthetic mocks whose internal tables are inconsistent. Test against real independently decodable files (e.g., FFmpeg H.264 `.MOV` checked with `ffprobe`, plus saved real N3 clips), corrupt one structural property at a time (media length, chunk offsets, table counts), and verify our accept/reject verdict matches real decoding.
   - **End-to-end producer → consumer chains:** Never test goggles C/shell code and PC Python code only in isolation. Execute the full handoff chain (e.g., worker exits with stale active status → renderer reaps → PC `read_live()` refreshes → UI button starts the next recording).
   - **Identical hostile byte corpus for every parser:** Feed the exact same malformed and contradictory byte payloads (missing trailing newline, duplicate conflicting keys, garbage lines) through both goggles and PC parsers and assert they agree on every case.
   - Every proposed rule or fix must be proven to **fail before the fix and pass after**. If any check could not be run, explicitly label it `[ASSUMPTION]` / unexecuted.

5. **Hard stops against "benign" dismissals, narrow patches, and bypassed wrappers:**
   - **Never dismiss a spotted gap or warning as "benign" or "unlikely":** If you notice any spec deviation, unchecked branch, or warning from another agent/tool (e.g., an unchecked box length when a flag is nonzero, or a note that Windows text mode hides `\r`), you are **forbidden** from waving it past. Either (a) fix it immediately, (b) prove with an executable test that it cannot break the invariant, or (c) surface it explicitly as an **open unresolved gap** before claiming ready.
   - **Enumerate the full spec/input space — never stop at the reviewer's exact fixture:** When fixing a validator, ownership rule, or parser, list **every** required table/field/state/byte class in that contract (e.g., all five `stbl` tables: `stsd`, `stts`, `stsc`, `stsz`, `stco`/`co64`; all pre-start states: known, unknown, absent, idle placeholder, untracked older file, failed directory scan; all line endings: `\n`, missing `\n`, `\r`, `\r\n`, `\0`) and test every single one.
   - **Never bypass the production wrapper in probes:** When testing across a subprocess, shell, ADB, or I/O boundary, execute through the **actual production wrapper** (e.g., `DeviceController._run(..., text=True)`), not a hand-rolled binary `subprocess.run()` that hides encoding or newline conversion.

## Mechanical Engineering Harness (Enforced by Hooks)

Workspace hooks (`.agents/hooks.json` and `.claude/settings.json`) mechanically enforce three gates via `tools/agent_harness/harness.py` and `tools/agent_harness/blind_review.py`:

1. **Pre-Code Gate (blocks edits to `src/`, `device/`, `host/`):**
   - Run `python tools/agent_harness/harness.py init-gate` and complete all 4 sections in `.agents/gates/<branch>.md` (exact promise, boundary/tooling check, data-model/identity check, and >= 3 concrete adversarial break attempts) before editing production code.
2. **Zero-Context Blind Adversarial Review (blocks `git commit` and triggers `Stop` check):**
   - Before committing or claiming production changes are ready, run `python tools/agent_harness/blind_review.py`. It launches a fresh, zero-context reviewer on the promise + diff and stamps `.agents/gates/<branch>.verdict.json` with the exact diff SHA-256. Any subsequent code edit invalidates the verdict. `NONE` means that the reviewer gave no clear verdict: it blocks like a `FAIL` but counts no strike; run the review again.
   - **Evidence:** before you run it, fill in section `## 5. Evidence` of the gate file: `### Command` (what you ran against this code), `### Result` (its real output), `### Weak case` (the weakest or most hostile input that you ran, with its output), `### Not proven`, and `Diff:` with the output of `python tools/agent_harness/harness.py diff-sha`. If a part is missing, or the code changed since, the review is a `FAIL` without a strike. The reviewer checks the evidence too. Any later edit of it invalidates the verdict.
3. **Two-Strike Hard Stop (blocks 3rd edit cycle on the same subsystem):**
   - Each `FAIL` from `blind_review.py` increments `.agents/gates/strikes.json`. At 2 strikes on a file/subsystem, edits are blocked until you stop patching, present 2–3 structural redesign or scope options to the user, and obtain explicit approval for `python tools/agent_harness/harness.py strike approve-redesign <target> --note "..."`.
4. **Never bypass, tamper with, or disable harness hooks or gate/verdict/strike state.** If a hook blocks you, satisfy the gate or escalate to the user.
