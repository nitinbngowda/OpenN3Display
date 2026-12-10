# Contributing to OpenN3Display

Contributions are welcome! Because this project interacts with consumer hardware (DJI Goggles N3), please follow our safety and licensing guidelines strictly.

## Safety Rules for Device Changes
1. **Never modify stock partitions or stock files** (`/system`, `/boot`, `/recovery`, `/vendor/mod_pc_display.so`, `/vendor/mod_display_hook.so`, `fstab`).
2. **Never enable persistence at boot for `/vendor` `.so` mods.** Experimental `.so` files must only be launched on demand and must cleanly restore stock UI (`setprop dji.glasses_service 1`). Optional boot persistence must stay confined to `/cache/upgrade_test` (zero `/vendor` writes, 1-click removable).
3. **Always keep `/vendor` read-only** outside atomic `temp -> sync -> rename -> chmod -> md5 -> ro` writes.
4. **Never bypass SELinux policy** (`setenforce 0`) or relabel system directories.
5. **Measure before optimizing**: latency claims must be backed by glass-to-glass camera measurements (120/240 fps phone footage of a millisecond clock).

## Licensing & Clean-Room Policy
- OpenN3Display is **MIT licensed**.
- Do **not** copy AGPL-3.0 or GPL-3.0 code from external projects (`E420Z` reference mod, `tinkerglass`, `OpenG3`, `toolya`). Citing public MIT documentation or independent reverse-engineering findings is encouraged with attribution in `docs/REFERENCES.md`.

## Development Setup
```powershell
python -m pip install -r requirements.txt
python -m pip install -e .
pytest -v
python -m openn3display
```
