MLB Bobblehead Battle now has sound, and pausing a match no longer crashes it. MLB Bobblehead
Pros is unchanged from v0.1.1.

## What's new

- **Battle has audio.** Music, sound effects, crowd and commentary now play in MLB Bobblehead
  Battle, which was silent in v0.1.0 and v0.1.1. The sound was being decoded all along but its
  mixer produced silence: one of Battle's recompiled audio functions had been cut one
  instruction short and skipped a call.
- **Pausing in Battle works.** Pausing during a match used to close the game with a call to a
  function that hadn't been recompiled; that function is now included.

## Known issues

- **Battle's field panels score the wrong square.** When a ball rolls to a stop on the panel
  field, the game scores the square next to it on the third-base side (for example a SINGLE
  instead of the OUT under the ball). Foul balls are judged correctly. This is being traced.
- Everything else is as in [v0.1.0](https://github.com/Wndwsqrrl/MLBBobble-recomp/releases/tag/v0.1.0);
  see the README's [Known issues](https://github.com/Wndwsqrrl/MLBBobble-recomp#known-issues).

## Downloads

| File | What it is |
|------|------------|
| `MLB-Bobblehead-Recomp-0.1.2-setup.exe` | Installer: adds both games to the Start menu (and optionally the desktop) and to Installed apps |
| `MLB-Bobblehead-Recomp-0.1.2-portable.zip` | The same files without installing: unzip anywhere and run `MLB Bobblehead Launcher.exe` |
| `SHA256SUMS.txt` | Checksums for both |

## Upgrading

Run the new installer over v0.1.1 or v0.1.0, or unzip the portable zip over your old folder.
Your game folders, settings and saves are kept.
