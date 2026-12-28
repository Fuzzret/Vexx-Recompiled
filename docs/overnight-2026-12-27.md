# Overnight work, 2026-12-27: notes and recommendations

On the local branch `overnight` (on top of `language-setting`), not pushed.

## Done

| Change | Checked how |
|---|---|
| Quitting waits (6 s at most) until the game has left its files alone for a second. **This lost saves before** | Window closed at the first sign of a save: the old build left 1 of 3 files; the new one all 3, and that save loads |
| New effects no longer stop the picture: a shader for any combiner program draws them while worker threads build their own | World 3, empty shader cache: longest frame 2387 ms before, 87 ms after. `rc_any_check`: 900 random programs alike in both, 5 of 5 planted faults caught |
| The frame cap waited a whole extra frame after any frame over 83 ms, on Windows and Linux; fixed, and a precise timer replaces the sleep | By reading and the pace log; gain not measured |
| The drawing thread sleeps until the game submits work | Uncapped `ac1`: 118 fps against 104, one run each |
| `[game] background=` and F10 "In the background": play, mute (new default) or pause | Picture and sound stop in a pause and go on after it, twice in a row; the same in a movie (with a stand-in for the other window) |
| Level select grouped by the titles the game shows | Titles read off the screen in tours in two orders |
| First run: a line at the bottom says how to open the menu | Looked at |
| A damaged `vexx_shaders.bin` keeps its good part | Flipped byte, cut short, garbage and empty file |
| Linux: `language=` in the ini, and quitting waits for a save | Compiles for x86-64 and arm64; **not run** |
| Installer: rebuilt | The build before the level titles and the frame cap: silent install from the disc image, game ran, uninstall left nothing. The last one was only built |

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
6. Next, if wanted: compressed 16-bit textures on the R36S; offering the memory
   and vertex-compiler fixes to XboxRecomp.
