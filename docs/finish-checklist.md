# What "finished" means, and what is left

"Finished" is not defined anywhere in the repo yet, so this note proposes a
definition and lists what stands between the current state and it. Tick items
as they are confirmed *by play*, not by reading code: several earlier
conclusions in `status.md` were wrong until the game was actually run.

Starting point (2026-12-19): the Windows build reaches the title screen and
plays the tutorial area of Timberdale with picture, sound and a pad or
keyboard. Nothing has been played past that, and the Linux/R36S build has
never been run.

## 1. Definition of done

Proposed bar for a **1.0 on Windows**:

- A new game can be played from the title screen to the final credits without
  a crash, freeze, soft-lock or progress-blocking graphical fault.
- Saving, quitting and loading again restores the game.
- Playable at a steady 60 fps on a mid-range PC from the last five years
  (the 2012 test laptop does not have to reach it).
- Someone with their own copy of the game and the numbered scripts can build
  and run it without help.

Linux and R36S are a **separate, later milestone**; they are not needed for
the Windows 1.0. Decide this explicitly (see section 8).

## 2. Known bugs to fix or consciously accept

| Item | Needed to close it |
|---|---|
| Intermittent crash in `sub_001B1A20+0x9B` (AddRef-style call gets `0xFE000198`), about 2 in 5 runs, during loading or menus | Root cause found and fixed, then 20 clean starts in a row. This is the biggest blocker: a crash on startup is what a player sees first |
| Freeze with VSync off, and a crash in the sound code in the same mode | Fix, or lock VSync on and remove the option so no one can reach it |
| Depth fighting on paintings (Timberdale starting room) | Confirm by play that the depth offset fix works |
| 60 fps not reached (37-40 in heavy scenes) | Measure on the worst scenes in the game, then vertex programs on the GPU / running ahead of the renderer; accept a lower target if the bar in section 1 is met |
| Not modelled: bump-env and dot-product texture modes, cube maps, depth textures | Find out which, if any, Vexx uses where (section 4), then implement only those that show |
| Stored mipmaps ignored (distant DXT textures shimmer) | Check it is visible in play; fix if so |
| Pre-transformed batches draw as stage 0 x vertex colour | Check HUD, menus and effects look right |

## 3. Playthrough coverage

None of this has been done beyond the first area. For every level/world:

- [ ] Loads without a crash (3 attempts each)
- [ ] No flicker, missing geometry, black or white textures, wrong haze
- [ ] Water, fire, smoke, particles and other effects look right
      (the smoke look is tuned by eye, `[effects]` in the ini)
- [ ] Cutscenes and FMV play with sound in sync
- [ ] Boss fights complete
- [ ] Moves, pickups, doors, switches and collectibles all work
- [ ] No soft-lock, and no place you fall out of the world
- [ ] Transitions between levels and back to the hub work

Then once, end to end: a full run to the credits, with the log kept.

Record fixes in `status.md`'s table as before, and keep screenshots of
anything still wrong in `docs/screenshots/`.

## 4. Rendering

- [ ] List every combiner program the game uses and confirm none logs
      `[GPU11] combiner program ... FAILED`
- [ ] No `[PBDIAG]` or `segment walk left guest RAM` lines in a full run
- [ ] 4:3, 16:9 and stretch each checked; decide whether `16:9` is supported
      (if Vexx ignores the widescreen flag it only stretches: say so in the
      README)
- [ ] Every resolution scale (1x-4x) and texture filter setting works and
      can be changed from F10 without a glitch
- [ ] Windowed, fullscreen, and switching between them (F11, Alt+Enter) with
      no leftover artefacts; alt-tab away and back
- [ ] Runs on AMD, Intel and NVIDIA GPUs (only one machine tested so far)
- [ ] Minimum and recommended specs written down from those tests

## 5. Input

New this session, so untested in play:

- [ ] Every default key does what the README says
- [ ] Rebind a few controls in `[keys]`, restart, confirm they stick; try a
      mouse button, `none`, a key bound to two controls, and a bad name
- [ ] `diagonal=round` feels right for walking; `full` still works
- [ ] Mouse look (`look=1`): sensitivity, invert, F7 toggle, cursor released
      on alt-tab, on F10, and on exit; does not fight the F10 menu
- [ ] An Xbox/XInput pad, a non-Xbox pad if possible, pad and keyboard at once
- [ ] `[controls]` remap and invert with a real pad
- [ ] Menus fully usable with keyboard only
- [ ] Decide whether to add a controls page to the F10 menu so the ini is
      not the only way to rebind
- [ ] Vibration, if the game uses it

## 6. Sound and video

- [ ] Music, effects and speech present in every level; no crackle, drift or
      cut-outs over a long session (30+ minutes)
- [ ] Sound correct after alt-tab and after a stall
- [ ] FMVs: picture, sound, skipping them

## 7. Saves and settings

- [ ] Save, quit, restart, load: progress, items and settings restored
- [ ] Saves written to a sensible place (check the path; consider whether it
      should sit beside the exe or in the user's profile) and survive a
      rebuild
- [ ] Overwriting, deleting and a full or read-only drive fail gracefully
- [ ] `vexx_settings.ini`: missing file, missing keys, garbage values and an
      older file from a previous version all load safely
- [ ] Hand-editing the ini while the game runs does not corrupt it

## 8. Stability and performance

- [ ] 20 consecutive cold starts with no crash (section 2's first item)
- [ ] 2-hour soak: memory flat, no growing frame times, no freeze
      (2026-12-22: 90 minutes at 60 fps with flat memory, but nearly all of it
      in the title and demo loop, so still to do in play)
- [ ] Frame-rate table per level on the test machine and one faster one
- [ ] Frame pacing: no 10-second hitches (the old status report fix), none
      from shader building on first sight of an effect (consider caching
      combiner shaders)
- [ ] A closed window always exits the process and leaves no stray `Vexx.exe`
- [ ] Logs useful but not huge: `vexx_stderr.txt` was 1.2 MB after one short
      run; cap or switch off the per-draw and per-read lines for normal play

## 9. Build and release

- [ ] Clean-machine build following only the README: scripts 01-04, with
      only the stated requirements installed; fix whatever is missing
- [ ] The pinned XboxRecomp commit plus `patches/xboxrecomp-local-changes.patch`
      applies cleanly (regenerate after every change in `xboxrecomp/`)
- [ ] Release build checked on a PC that has no Visual Studio (runtime DLLs)
- [ ] CI (`.github/workflows/ci.yml`) green; tests for the push buffer reader
      (`tests/nv2a_pb_walk`) and the input layer still pass after this
      session's changes
- [ ] Tagged release builds from `release.yml`
- [ ] Version number shown somewhere (title bar or log)
- [ ] README: status section brought up to date (it says "Work in progress"),
      screenshots added (the folder is still empty), controls documented

## 10. Legal and housekeeping

- [ ] Confirm no game files, no generated code and no `Vexx.exe` ever enter
      the repo or a release (the exe is built from code generated from the
      game)
- [ ] Licence notices for XboxRecomp and any other third-party code are kept
- [ ] Loose screenshots in the repo root (`F8.png`, `F9.png`,
      `F8 and F9.png`, `no F9 or F8.png`, `Untitled.png`) moved to
      `docs/screenshots/` or removed
- [ ] The F8 / F9 debug switches decided: keep, hide behind an environment
      variable, or remove, so players do not press them by accident

## 11. Linux and R36S (separate milestone)

Nothing has been compiled or run. If this is in scope for "finished":

- [ ] Linux build compiles and reaches the title screen
- [ ] Controls: the `[keys]` and `[mouse]` settings are Windows only; either
      port them or document the fixed keys
- [ ] R36S: the checks in `first-runs.md`, then the performance work in
      `r36s-optimization.md`; the Cortex-A35 may simply be too slow, so set a
      minimum acceptable frame rate beforehand
- [ ] PortMaster package installs from a clean SD card on ArkOS, dArkOS and
      ROCKNIX

## Suggested order

1. Fix the intermittent startup crash (section 2). Nothing else is worth
   polishing while one run in two or three dies.
2. Play the whole game once, logging every fault into a list (section 3).
3. Fix what that list shows, worst first; re-check the unmodelled texture
   modes against it rather than building them speculatively.
4. Performance (60 fps) on the scenes that proved worst.
5. Input checks (section 5) alongside, since they are quick.
6. Soak, clean-machine build and release housekeeping last.
