# Recommendations (2026-12-22)

## Needs you

1. **Release the work since v0.1.0-beta.3** (`status.md`): a much lighter load
   on the processor, the menu from a controller, bug report files and safer
   updates.
2. **Play a long session** (an hour or more, through many levels and doors). If
   anything goes wrong, use F10, "Make a bug report file".
3. **Try a real controller on Windows:** open the menu by clicking both sticks,
   and check button remapping and rumble. None of this has met a real pad.
4. **Try it on the R36S.** Build with `r36s/build.sh` (needs Docker), play five
   minutes, keep `ports/vexx/log.txt`, then again with `quality=speed`.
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
| Build new effect shaders off the drawing thread | The half-second hitches (most seen in `waterhead_interior`) are dozens of effects compiled back to back, 15 to 60 ms each, the first time they are drawn: 1.6 to 1.9 s in all there with an empty `vexx_shaders.bin`, at any optimisation level |
| Wait for a save to finish before "Quit to desktop" or closing the window | Both end the program at once; a save being written would be cut |
| Mute or pause while another window has the focus | Sound and the game carry on today |
| Compressed 16-bit textures on the R36S | Less memory traffic |

## Feature ideas

- A level select that names levels as the game does, not by file.
- A short on-screen hint in the game, the first time it runs, for the settings
  menu: a controller player only reads of it at the end of setup.
- Screenshots in the README. Some PNGs lie loose in the project folder; keep or
  delete them.

## Known limits

- `w6_minigame_fighthar` started directly shows an arena with nothing to play;
  see `status.md`.
- Level select works only once a saved or new game is running.
