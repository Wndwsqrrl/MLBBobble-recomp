Adds [RecompLauncher](https://recomplauncher.com) support. The games themselves are unchanged
from v0.1.0: the same recompiled programs and settings.

## What's new

- **Plays from RecompLauncher.** The portable zip now carries `recomplauncher.json`. In
  RecompLauncher, pick each game's extracted folder (the one with `default.xex`) once, then
  press Play on MLB Bobblehead Pros or MLB Bobblehead Battle. Each game has its own page,
  saves and play time there.
- **`--game <folder>`** for the launcher's `--play pros` / `--play battle`: uses that game
  folder for one start, without changing your setup.
- Started by RecompLauncher, the games keep their saves, shader caches and logs in its data
  folder. Opened on its own, the launcher works exactly as in v0.1.0 and keeps using
  `Documents\bobbleheadpros\`.

## Downloads

| File | What it is |
|------|------------|
| `MLB-Bobblehead-Recomp-0.1.1-setup.exe` | Installer: adds both games to the Start menu (and optionally the desktop) and to Installed apps |
| `MLB-Bobblehead-Recomp-0.1.1-portable.zip` | The same files without installing: unzip anywhere and run `MLB Bobblehead Launcher.exe` |
| `SHA256SUMS.txt` | Checksums for both |

## Upgrading

Run the new installer over v0.1.0, or unzip the portable zip over your old folder. Your game
folders, settings and saves are kept.

Known issues are the same as in [v0.1.0](https://github.com/Wndwsqrrl/MLBBobble-recomp/releases/tag/v0.1.0)
(Battle has no audio). See the README's
[Known issues](https://github.com/Wndwsqrrl/MLBBobble-recomp#known-issues).
