# Update banner in the app window

**Goal:** someone who opens the app sees at once that a new version is out, on any tab, without opening Device and clicking **Check for updates**.

**Today:** the app checks 5 s after it opens, but announces each version once ever, as a card on the tab that is open at that moment. If the app is reading the goggles at that second, the check waits 60 s.

## Approaches

| | Good | Bad |
|---|---|---|
| A. Pill in the header | Nothing moves | Room for a few words only |
| **B. Bar under the header (owner's pick, 2026-12-24)** | Seen on every tab, tabs stay put, room for one line and three buttons | The page moves down 70 px |
| C. Drawer from the top edge | Hardest to miss | Covers the tabs |

## Behaviour

- The bar slides out from under the header (about 0.3 s, at once if Windows animations are off) and pushes the page down. It is the same bar on every tab.
- It comes back each time the app opens until the app is updated. **Later** hides it until the next start. **Check for updates** brings it back at once.
- One bar shows the whole update: available, downloading with a progress line, restarting, ready but busy (**Stop and update**), failed (**Try again**), updated (**Close**).
- An offer never appears while streaming, installing or uninstalling. A download that finishes then waits in the bar.
- A copy that cannot update itself gets **Open releases**.
- The release's first line is shown only if the notes open with a short plain sentence (75 characters or less). Otherwise the bar says that settings are kept and the app restarts once.
- While the goggles are being read the check tries again after 5 s, not 60 s.
- `flow.update_banner(m)` decides what to show, without Tk. `ui/banner.py` draws and moves it. `update.py` still never touches the goggles.

**Not included:** skipping a version for good, notices outside the window, changes to how an update is downloaded, verified or swapped.
