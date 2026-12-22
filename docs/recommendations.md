# Recommendations (2026-12-22)

## Needs you

1. **Release the fix for crashes after level changes.** v0.1.0-beta.2 has the
   fault; see `status.md`. The installer built from this work was installed from
   a test disc image and passed the level tour.
2. **Play a long session** (an hour or more, through many levels and doors). If
   anything goes wrong, keep `vexx_log.txt` and `vexx_log_previous.txt`.
3. **Try it on the R36S.** Build with `r36s/build.sh` (needs Docker), play five
   minutes, keep `ports/vexx/log.txt`, then again with `quality=speed`.
4. **Try a real controller on Windows:** button remapping and rumble have never
   been used with one.
5. **On a lit 144 Hz display, try the 72 fps cap** (F10) and say whether it is
   smoother than 60.

## Before a release

- Rebuild the installer and install from it once, after any further change.
- Run `py -3 tools/level_tour.py`, once as it is and once with
  `--set vsync=0 --set fps_cap=0 --secs 2 --rounds 3`. The second hops quickly
  and is what found the level-change crash.
- Run `r36s/build.sh` once from a clean checkout.
- Keep to the v0.16 translator. The v0.19 output is untested and the Microsoft
  compiler gets stuck on it.
- Try `VexxSetup.exe` with a real disc dump on a PC without developer tools.

## Worth doing next

| What | Why |
|---|---|
| Offer the memory and vertex-compiler fixes to XboxRecomp upstream | Other games will meet them |
| Widescreen and key remapping on Linux | Windows only today |
| Cache built shaders on the R36S | Avoids a hitch the first time an effect appears |
| Build new effect shaders off the drawing thread | A first appearance still costs 15 to 60 ms |
| Stop the game thread spinning while it waits for the graphics card | Frees a core; seen in `sub_00191DD0` on a busy PC |
| Compressed 16-bit textures on the R36S | Less memory traffic |

## Feature ideas

- A "copy log for a bug report" item in the F10 menu.
- A level select that names levels as the game does, not by file.
- Screenshots in the README. Some PNGs lie loose in the project folder; keep or
  delete them.

## Known limits

- `w6_minigame_fighthar` started directly shows an arena with nothing to play;
  see `status.md`.
- Level select works only once a saved or new game is running.
