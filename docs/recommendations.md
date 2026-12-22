# Recommendations (night of 2026-12-21 to 22)

## Needs you

1. **Try it on the R36S.** This decides everything else about its speed.
   Build with `r36s/build.sh` (needs Docker), play five minutes, and keep
   `ports/vexx/log.txt`. Then again with `quality=speed`. If that is barely
   faster, the processor is the limit; if much faster, the graphics chip is.
2. **Try a real controller on Windows:** button remapping and rumble are
   written but have never been used with one.
3. **Play a long session** (an hour or more, through many levels). Two rare
   faults were seen once each on a build that has since changed; see "Black
   screen after Quit to Menu" in `status.md`. If anything goes wrong, keep
   `vexx_stderr.txt`.
4. **Keep VSync on** in normal play. The rare faults so far were seen with it
   off.

## Before a release

- Run the numbered scripts and `r36s/build.sh` once from a clean checkout.
  Script 02, `build.sh` and `Vexx.sh` were changed and only checked for syntax.
- Do not regenerate the game code with the v0.19 translator yet. Its output is
  untested and the Microsoft compiler gets stuck on it. Script 02 now keeps the
  old code as `gen-<date>`. The installer has the v0.16 translator, which does
  reproduce the present code; script 02 still runs v0.19.
- Try `VexxSetup.exe` with a real disc dump and on a PC without developer tools.
  So far it has run on one PC, with an image rebuilt from the extracted files.
- Look at widescreen `stretch` and the split-screen minigames.

## Worth doing next

| What | Why |
|---|---|
| Widescreen and key remapping on Linux | Windows only today |
| Cache built shaders on the R36S | Avoids a hitch the first time an effect appears |
| Compressed 16-bit textures on the R36S | Less memory traffic, if the graphics chip is the limit |
| Repair `tests/nv2a_vsh` | It has not linked since the v0.19 update |
| Offer the memory fix to XboxRecomp upstream | Any game that frees GPU memory at level changes runs out the same way |

## Known limits

- `w6_minigame_fighthar` crashes when started directly; it expects a match set
  up from the menu, which has not been tried.
- Level select works only once a saved or new game is running.
