# Contributing to OpenN3Display

Bug reports, test results, ideas and pull requests are welcome. For anything bigger than a small fix, **please open an issue first** so we can agree on the approach. Because this project interacts with consumer hardware (DJI Goggles N3), please follow our safety and licensing guidelines strictly.

## Safety Rules for Device Changes
1. **Never modify stock partitions or stock files** (`/system`, `/boot`, `/recovery`, `/vendor/mod_pc_display.so`, `/vendor/mod_display_hook.so`, `fstab`).
2. **Never enable persistence at boot for `/vendor` `.so` mods.** Experimental `.so` files must only be launched on demand and must cleanly restore stock UI (`setprop dji.glasses_service 1`). Optional boot persistence must stay confined to `/cache/upgrade_test` (zero `/vendor` writes, 1-click removable).
3. **Always keep `/vendor` read-only** outside atomic `temp -> sync -> rename -> chmod -> md5 -> ro` writes.
4. **Never bypass SELinux policy** (`setenforce 0`) or relabel system directories.
5. **Measure before optimizing**: latency claims must be backed by glass-to-glass camera measurements (120/240 fps phone footage of a millisecond clock).
6. **Say what was tested where:** every fix or feature comes with Python and/or C regression tests and matching `SHA256SUMS.txt` manifests, and its description separates what was verified on the PC from what was verified on live N3 goggles. Changes not yet run on the goggles go into the checklist in [docs/AGENT_KT.md](docs/AGENT_KT.md) §7.2.

## Licensing & Clean-Room Policy
- OpenN3Display is under `GPL-3.0-or-later` ([LICENSE](LICENSE)). By sending a pull request you agree that your part is published under that license, and for our own programs with the linking permission in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) section 1.1.
- Files taken from OpenDJI and djAI stay under MIT ([LICENSE-MIT](LICENSE-MIT)). Keep their notices.
- New files need the matching `SPDX-License-Identifier` line.
- The Analog SDR components (`device/analog-sdr/s2_sdr_daemon_n3.c`, `s2_ap_hook.c`, `s2_cp_hook_n3.c`, `sdr/*`) descend from AnalG3N. Never include them in `n3_analog_disp`, `mod_n3_menu.so`, `n3_video0_rx` or `n3_dxgi_nvenc`: the linking permission those programs need does not cover AnalG3N's code.
- Do **not** copy AGPL-3.0 code from external projects (`E420Z` reference mod, `tinkerglass`, `OpenG3`, `toolya`). Citing public documentation or independent hardware findings is encouraged with attribution in [docs/REFERENCES.md](docs/REFERENCES.md).

## Knowledge Transfer & Architecture Docs
- **New developers / AI agents:** Start with [docs/AGENT_KT.md](docs/AGENT_KT.md) (§0–§7; §7.2 lists the changes on `dev` that still wait for a test on the goggles) and [docs/ANALOG_RESEARCH.md](docs/ANALOG_RESEARCH.md) for authorized receive-only project scope, N3 (`e3t_zv300`, `01.00.0900`) memory/IPC reference tables, forensic methodology, negative-result traps, and non-blocking PowerShell/ADB workflows.

## Development Setup
```powershell
python -m pip install -r requirements.txt
python -m pip install -e .
pytest -v
python -m openn3display
```

To build the N3 Analog userspace programs on Linux, use the container described
in [docs/BUILDING-LINUX.md](docs/BUILDING-LINUX.md). It only covers the device
build; the Windows app and PC streaming sender still build on Windows.
