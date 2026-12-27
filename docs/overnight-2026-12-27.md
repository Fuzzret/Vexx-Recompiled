# Overnight work, 2026-12-27: notes and recommendations

The session stopped after about an hour (usage limit), not at 8:00. The work is
on the local branch `overnight` (on top of `language-setting`), not pushed.

## Done

| Change | Checked how |
|---|---|
| New effects no longer stop the picture: a shader for any combiner program draws them while worker threads build their own (`VEXX_GPU_ANY=0` turns it off, `2` uses only it) | World 3, one copy, empty shader cache: longest frame 2387 ms before, 87 ms after. `rc_any_check` compares both shaders on random programs: 900 of 900 alike, and it caught 5 of 5 planted faults. Tour of all levels: 65 of 65 |
| The drawing thread sleeps until the game submits work (`RECOMP_GPU_WAKE=0`: as before) | Uncapped `ac1`: 118 fps against 104, same processor use, **one run each**. World 1 tour clean |
| Quitting waits (6 s at most) until the game has left its files alone for a second | Closing with no save running takes 0.06 s. **Not tried during a save** |
| `[game] background=` and F10 "In the background": play, mute (new default) or pause | Pausing and closing while paused seen in the log. **Coming back from a pause, and the sound after it, not tried** |
| First run: a line at the bottom says how to open the menu | **Not looked at** |
| `VEXX_PACE_LOG=1`: where frame time goes, once a second | Used |
| A damaged `vexx_shaders.bin` keeps its good part | **Not tried** |

The F10 panel is one row taller; also not looked at.

## Try first

1. Save, and quit at once from F10; load that save.
2. Set "In the background" to Pauses; switch away for a minute, in a level and
   in a movie; come back and listen.
3. Delete `vexx_settings.ini`, start, and look at the hint and the menu.

## Not done

- The full tour and the VSync-off hops with the final build (only World 1 ran;
  the 65-level tour was before the sleep, quit and background changes).
- The installer was not rebuilt, the Linux build and `Vexx_gles` not compiled.
  The toolkit changes touch code the Linux build shares.
- Language setting for Linux; long soaks; names in the level select.

## Recommendations

- **Level names.** The disc has them, three a world: 1 Timberdale, The Overwood,
  The Neverglades; 2 Dragonreach, Temple of Nanyk, Daggercrag; 3 Summit of the
  Sages, Tempest Peak Manor, Talon's Maw; 4 Undertow Tower, Submarilis, The
  Below; 5 Devil's Well, Pyroseum, Sorrow's End; 6 Frostblight Mill, Mirrorrim,
  Citadel of Shadows. Which file is which still has to be seen in the game.
- **Measure with nothing else running.** Godot, VR programs and a VirtualBox
  machine shared the graphics card; the same build gave 12 and 60 fps minutes apart.
- Both repositories' git config has the private address. Set the no-reply one
  there, so that no commit can carry it by accident.
