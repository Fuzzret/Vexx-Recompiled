# Recommendations (2026-12-28)

## Needs you

1. **Play beta 5 with a real controller on Windows**, start to finish if
   possible: the menu (click both sticks), button remapping and rumble too. None
   of this has met a real pad.
2. **Try it on the R36S**, or ask for a volunteer. Build with `r36s/build.sh`
   (needs Docker), play five minutes, keep `ports/vexx/log.txt`, then again with
   `quality=speed`. The Linux build has only ever been compiled.
3. **Try `VexxSetup.exe` on another PC**, without developer tools and with a
   real disc dump.
4. **On a lit 144 Hz display, try the 72 fps cap** (F10) and say whether it is
   smoother than 60.
5. **Compare the yellow poles** in `lighthouse` and `risingarena` with footage
   of an Xbox.

## Before a release

- Rebuild the installer and install from it once, after any further change.
- Run `py -3 tools/level_tour.py`, once as it is and once with
  `--set vsync=0 --set fps_cap=0 --secs 2 --rounds 3`. The second hops quickly
  and is what found the level-change crash.
- Run `r36s/build.sh` once from a clean checkout.
- Keep to the v0.16 translator. The v0.19 output is untested and the Microsoft
  compiler gets stuck on it.
- After a change to memory or level loading, hop levels for an hour in one
  session. The first fix of the endless loading screen passed 725 loads and
  still failed at about 1000.

## Worth doing next

| What | Why |
|---|---|
| Offer the memory and vertex-compiler fixes to XboxRecomp upstream | Other games will meet them |
| Compressed 16-bit textures on the R36S | Less memory traffic |

## Feature ideas

- Screenshots in the README. Some PNGs lie loose in the project folder; keep or
  delete them.

## Known limits

- `w6_minigame_fighthar` started directly shows an arena with nothing to play;
  see `status.md`.
- Level select works only once a saved or new game is running.
