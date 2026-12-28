# Overnight work, 2026-12-27: notes and recommendations

On the local branch `overnight` (on top of `language-setting`), not pushed.

## Done

| Change | Checked how |
|---|---|
| Quitting waits (6 s at most) until the game has left its files alone for a second. **This lost saves before** | Window closed at the first sign of a save: the old build left 1 of 3 files; the new one all 3, and that save loads |
| **A level that never finished loading in a long session**, two causes. Freed memory was not joined up again (`RECOMP_HEAP_RECLAIM=1` now), and the game's own heap grows a little with each level until it asks for more than the 64 MB we mapped (128 MB mapped now; the game is still told 64) | Seen after 37 levels in the overnight soak. With the first fix alone, two of three copies still failed, after 979 and 999 loads. With both, the same level orders: three copies, 1261 loads each, none stuck; peak 73 of 112 MB |
| Two of our own pointer checks took addresses above 64 MB for damage and dropped the texture | Forced the heap above 64 MB: white bars and no dialogue box before; after, all 65 levels ran and the sound matches |
| New effects no longer stop the picture: a shader for any combiner program draws them while worker threads build their own | World 3, empty shader cache: longest frame 2387 ms before, 87 ms after. `rc_any_check`: 900 random programs alike in both, 5 of 5 planted faults caught |
| The frame cap waited a whole extra frame after any frame over 83 ms, on Windows and Linux; fixed, and a precise timer replaces the sleep | By reading and the pace log. In three quiet comparisons of all the changes, the longest frame at 60 fps went from 26-29 to 18 ms, uncapped from 23-27 to 10 ms |
| The drawing thread sleeps until the game submits work | No faster: 139 to 149 fps uncapped before and after, in three quiet comparisons (an earlier single run said 118 against 104). Processor use at 60 fps not clearly different either |
| `[game] background=` and F10 "In the background": play, mute (new default) or pause | Picture and sound stop in a pause and go on after it, twice in a row; the same in a movie (with a stand-in for the other window) |
| Level select grouped by the titles the game shows | Titles read off the screen in tours in two orders |
| First run: a line at the bottom says how to open the menu | Looked at |
| A damaged `vexx_shaders.bin` keeps its good part | Flipped byte, cut short, garbage and empty file |
| Linux: `language=` in the ini, and quitting waits for a save | Compiles for x86-64 and arm64; **not run** |
| Installer: rebuilt with everything above | Silent install from the disc image in 5 minutes. The installed copy then ran 4 h 45 min at normal settings: 513 of 520 level visits, the other 7 ended in "game over" (nobody steers); no crash, stall or memory error |

Tests: all 65 levels, 195 of 195 quick hops with VSync off, no crash, stall or
bad command stream; 82 toolkit tests pass, none fail (14 need Linux, SDL or
another setup). A minute in every level with the PC fully loaded: 51 of 65; in
13 the random player ran out of lives, and `gate_cinema` went on to its movie,
which plays right.

## Recommendations

1. **Release this.** The save fix alone is worth it.
2. **Try by hand:** a real controller and a long session.
3. **Run the Linux build** once, on the R36S or any Linux PC. Nothing written
   for it tonight has been run.
4. **Measure speed with nothing else running.** Godot and `VR-*` programs kept
   all 16 processors busy; the same build gave 7 and 60 fps a minute apart.
5. **Set the no-reply address** in both repositories' git config, which still
   has the private one, so that no commit can carry it by accident.
6. **Compare the yellow poles** in `lighthouse` and `risingarena` with footage of
   an Xbox. They are flat, bright yellow; the game asks for them opaque and with
   a plain yellow texture, so this is probably right.
7. Next, if wanted: compressed 16-bit textures on the R36S; offering the memory
   and vertex-compiler fixes to XboxRecomp.
