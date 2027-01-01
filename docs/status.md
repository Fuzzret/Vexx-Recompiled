# Status and where to resume

Notes from the graphics and performance work on the Windows build
(December 2026). Test machine: ThinkPad with an NVS 5400M, 8 logical CPUs.

## Linux (2026-12-31)

`installer/build_linux.py` makes `VexxSetup-Linux.run` (see
[installer/linux/README.md](../installer/linux/README.md)). Checked on one
system, Fedora 44 under WSL 2 with a virtual controller: install, update from
an installed copy, title screen, new game into the first level, save, load, quit
with Back+Start; on a bare Debian 11 root (glibc 2.31): the missing-library
message, install, and start with software rendering; and, after beta 8, on a
bare Arch root (glibc 2.44, SDL2 through `sdl2-compat` on SDL3): install,
update, menus with software rendering. Keys sent through a virtual X server
move and choose in the game's menus and the settings menu. Not checked: a real
Linux desktop or Steam Deck, a real pad or keyboard, sound by ear, playing past the first level. The first level
runs at 60 to 67 frames a second there on an RTX 3080 (most of the CPU time is
WSL's graphics driver); not measured on real Linux.

After beta 8, on the branch: a settings menu (both sticks, or F10), video
frames converted a row at a time (NEON on ARM; the menus' film was most of each
frame on the R36S), installer fixes (dragged paths, stopping it, folders with %
or $, a full drive), a download bar in the updater and the black screen below.

v0.1.0-beta.9 is a **draft** release (built from 9bda4df; `VexxSetup.exe` is
beta 8's file), waiting to be published. Its Linux installer was run as built:
new install, title to first level with the settings menu, and an update of a
beta 8 install through a local copy of the release list, which kept the save
and the settings. `aspect=16:9` on Linux keeps the title, menus, cutscenes, HUD
and pause screen in shape.

Also after beta 8: level select in the settings menu, silence while another
window has the focus (`background=play` keeps the sound), and the window class
and mixer name set so the desktop recognises the game. `VEXX_TOUR` now works on
Linux: all 65 levels loaded and drew in one run under a virtual X server, 8 s
each with no input, with no crash; start a new game first, there is no
`VEXX_BOOT_LEVEL` there. A second sweep with random walking, jumping and
attacking also had no crash. Two things about such sweeps: a player who runs
out of lives leaves every later level on "Game Over" (run them in groups of
about 12), and a script's late Start presses pause the first level.

Also checked on the branch: the Windows installer built from it installs and
plays with both discs (new game, level select), and its beta 9 Linux installer
with the European one.

**Open on Linux (and probably the R36S):**

- **Memory grows with each new level**, in anonymous memory, in 64 MB glibc
  heaps of the thread that draws. Windows stays near 300 MB. Detaching shaders
  after linking took 40 levels from 870 to 605 MB; the rest is not explained.
  About 400 programs are built over that many levels; the blocks are mostly
  32 KB, the size of Mesa's compiler slabs. Not measured on the handheld.
- **One segfault** entering `block_puzzle` on the GPU (WSL d3d12), with all
  guest registers zero (not the game's thread) at a page-aligned host address.
  Not seen again in three runs of the same levels under gdb. One in roughly
  700 level changes. `handle SIGSEGV nostop` and `break raise if $rdi == 11`
  get a backtrace; the runtime traps device registers with SIGSEGV.

Seen once, not explained: in `lighthouse`, while falling into the canyon, a
flat pale shape behind the HUD with straight, jagged edges, like a gap in the
scenery. Not compared with Windows or an Xbox.

Fixed on the way: no controller reached the game on Linux or the R36S (issue
#14), x86-64 crashed at start, and saving said the disk was full.

## Resume here (2027-01-01)

v0.1.0-beta.9 is published and PR #18 is merged. The R36S runs on a real device
(issue #19, from the tester of #14), with long streaks coming from the
characters.

On the branch `r36s-streaks-buttons`, not released: button swaps and two things
for the tester to try, `vertex_upload=safe` and `run_ahead=0`. Neither is known
to fix the streaks. The cause is not known. The ARM build was run under
qemu-aarch64 with Mesa's software renderer (scripts in `local-tools/arm/`): the
character in the main menu draws without streaks, also with the drawing thread
delayed. No level was reached there, and the attract movie is a video, so it
shows nothing about the renderer.

## Earlier: after beta 7 (2026-12-29)

v0.1.0-beta.7 is out, tagged on the `europe-release` branch, merged to `main`. What was done overnight on 2026-12-27 and how it was checked: [overnight-2026-12-27.md](overnight-2026-12-27.md).

Since then (2026-12-29): `VexxR36SBuilder.exe` (`installer/build_installer.py
--r36s`) builds the R36S port on a Windows PC from a disc image. Run on the
test PC: 157 s, and the program it makes asks only for SDL2, OpenGL ES and
glibc 2.29. That program has not been run, in an emulator or on a device. The
program is now `vexx.aarch64`: as `vexx` it was the same name as the `Vexx/`
folder on the card's file system. Issue #14 has a tester.

The European Xbox release builds with both builders (in v0.1.0-beta.7). All 65
levels load on Windows; the German cutscene videos open, their sound has not
been listened to.
Its addresses are in `installer/releases/eu.json`; a new address used in
`recomp_manual.c`, `main.c` or `optimize_gen.py` must be added there, or the
installer build stops. The European game asks the console for its language and
its scripts pick the cutscene by it, so `language=` now sets that too
(`xbox_SetLanguage`).

In this order:

1. Play beta 7 with a real controller, from start to finish if possible. After
   any trouble: F10, "Make a bug report file".
2. Issue #9 (German): the reporter was asked to try beta 7's German cutscenes.
   Close it when they say it is right, or fix what they list.
3. Fix what playing turns up, worst first.
4. Then the work in [recommendations.md](recommendations.md).

Not known yet:

- Why the game's own heap and its list of names grow with every level load. It
  matters only after thousands of loads (see "Known limit" below).
- Whether the endless loading screen was the cause of the freezes reported on
  2026-12-21.

## Earlier: the flicker

The flicker in Timberdale's starting room (fire, skylight, water, parts of the
UI) is fixed, confirmed by play on 2026-12-19. The cause was in our push buffer reader, not the game. Recording every guest
call for 24 frames (the `RECOMP_CALL_PROFILE` hook) showed the game issuing the
same draws each frame while the executor ran 60 to 89 of them. The earlier
conclusion here, that the game skipped the draws, was wrong: the method trace
only shows what the reader reads.

D3D's `RunPushBuffer` (`sub_00191460`) starts a stored push buffer in two ways:
a CALL with a record while the GPU may still be using it, and otherwise a plain
JUMP to it, with the buffer's last word patched to JUMP back
(`sub_00194EE0`). The reader took that JUMP for the end of the segment and
dropped everything up to the next kick. `pb_jump_back` in `nv2a_pb_scan.c`
follows it now; `tests/nv2a_pb_walk` covers both ways and the ring wrap.

## Playtest list (2026-12-21)

| Report | State |
|---|---|
| Scrolling message text and button prompts run outside the dialog border | Probably fixed: the game sets a scissor (`SET_WINDOW_CLIP_*`) that nothing modelled; it is now applied. Confirm by play |
| No Quit to Desktop | F10 menu: Quit to desktop (Enter twice) |
| Sound volume, surround and key remapping in a menu | F10 menu: volume (live), Stereo / Surround 5.1 (next start), Keyboard controls page |
| Game Bar recording shows the game in a corner | Process is now DPI-aware (per-monitor v2). Confirm with a recording on a scaled display |
| Game sometimes crashes when loading | One cause fixed 2026-12-22: GPU memory was never reused, so after about ten level loads the game stopped at "There's a problem with the disc you're using". The 2026-12-21 log shows a **freeze**, hub -> `sundial1`, no frame again; whether it had the same cause is not known. The stall reporter logs the game thread's call chain after 20 s without a frame (`[STALL]`); needs that log from the next freeze |
| Quit to Menu does nothing | Fixed; 16 of 16 on 2026-12-22, each from a different level. The confirm screen starts on No (red X): Up, then A |
| Water particles are black | Fixed (seen as black rings in `fish_pond` and `ruins`): they are a bump map that distorts the picture behind them, which was drawn as a plain texture. Confirm by play that these were the particles meant |
| Hub doors open but their texture stays | Needs a screenshot |

## Other open items

- **Painting depth fighting** (starting room of Timberdale). Depth offset was
  added and the game does use it (factor -0.25, units -1). Not yet confirmed by
  play.
- **Speed.** Batches now go to the graphics card as indexed triangles, each
  distinct vertex once. The opening of `ac1` went from about 42 to 98 flips/s on
  an RTX 3080 machine; not measured on the ThinkPad. The game thread still
  spends about two thirds of its time waiting in `sub_00191BD0` for the
  executor. Next steps: let it run ahead, or vertex programs on the card.
- **Intermittent crash in DirectSound's DoWork** (`sub_001B56DE` list walk).
  (1) An imported kernel address written through (`0xFE000198`): a zeroed page
  backs it (`main.c`). (2) A race: the game thread frees a stream while DoWork,
  which runs as a DPC, still has it queued. `RECOMP_GUEST_CPUS=one` only made
  it rarer (one crash in a sweep of about 100 level loads). The default is now
  `RECOMP_DISPATCH_GATE=1`, which keeps DPCs and raised threads from running
  beside each other. Test boots: 1 crash in 44 with neither, 0 in 64 with the
  gate, then 0 in a sweep of 104 levels. Not yet tried over hours of play.
- **A freeze with VSync off**, cause unknown, and one crash in the game's
  sound code in the same mode. Keep `vsync=1`.
- **Black screen after the title at very high frame rates** (Linux, found
  2026-12-31 under a virtual X server, which has no VSync): pressing Start left
  the screen black, the game flipping 500 to 900 times a second, in 10 of 11
  runs above about 400 fps; 8 of 8 at 144 to 360 passed. Cause: the space
  check screen (`initialspacecheck`) sets a variable to -1 from a 10 ms script
  step (`sub_00056330`). Its watcher (class `0x0020F2A8`, `sub_0013FDA0`) reads
  it once, on the event 0x1D that `sub_000AE790` sends a queued screen about
  five frames later. If the frames take less than 10 ms together, the watcher
  reads first, nothing asks again, and the main menu is never queued. Fixed
  in `recomp_manual.c` (both renderers): on the memory card screens a step due
  within one 60 fps frame runs on the next frame, as at 60 fps. With no frame
  ceiling, 8 of 8 runs at about 740 fps then reached the menu; new game and
  load also worked (the in-level save screen was not tried). The OpenGL ES
  renderer still never goes above 240 fps, for other screens that may have the
  same pattern. On Windows the fixed build does new game, save and load; the
  test PC holds at 144 fps with VSync off, so the freeze itself was not seen
  there. It may or may not be the VSync-off freeze above.
- **Not modelled:** dot-product texture modes and cube maps (sampled as 2D);
  no level uses either in the first seconds after loading. Bump-env, shadow
  maps and the game's own mip levels are done.
- **Crashes and wrong textures after level changes** (fixed 2026-12-22, both
  renderers). The renderer kept a copy of a surface after the game had freed it, and
  later wrote it back over whatever had been loaded there, such as the next
  level's texture records. Hopping through levels with VSync off, all 3 copies
  crashed; after the fix 195 of 195 loads ran with no crash and no bad texture.
  It now drops a surface once its memory changes hands (`owner_gone`). The
  OpenGL ES renderer, run on Windows through ANGLE, failed the same way (bad
  textures and a crash) and passed with the same fix. Not run on an R36S. The
  released v0.1.0-beta.2 does not have the fix.
- **The game thread no longer spins** (Windows, 2026-12-22). It polled the
  graphics fence in `sub_00191DD0`, a whole core; `vexx_fence_wait` now sleeps
  there, as on Linux. In Timberdale the thread went from 96% of a core to 11%,
  the program from 223% to 125%, and uncapped frame rates rose (53 to 131 fps
  in `ac1`, with other copies running). `VEXX_FENCE_SPIN=1` turns it off.
- **Bug reports:** the F10 menu writes `vexx_bug_report.txt`, and so does an
  unhandled crash when the player started the game (not when output is
  redirected). `VEXX_REPORT_QUIET=1` keeps Explorer from opening.
- **Controller in the F10 menu** (both sticks clicked): tried with a simulated
  pad only.
- **Updating with the installer** now replaces each file whole. Killing setup
  twice during the copy left every installed file intact. Installing into a
  folder named `vx Jöhn テスト` worked and the game ran from it.
- **Linux keys and widescreen:** the OpenGL ES renderer applies `[keys]` from
  the ini and keeps the section when it rewrites the file. `aspect=16:9`
  already gave the wider view. Both seen through ANGLE; Windows throws SDL's
  key events away there, so the key test used a temporary pass-through.
- **Last checks** (2026-12-22, evening). A soak of the beta 3 code, two copies
  for an hour: 375 of 390 level loads, the other 15 ended by the random input
  running out of lives; no crash, stall or bad texture. The installer built
  from the new work: 65 of 65 levels, then 195 of 195 quick loads with VSync
  off. Some levels hitch for half a second or more now and then (seen most in
  `waterhead_interior`), with either fence wait: effect shaders compiling for
  the first time (see recommendations).
- **Shader hitches** (2026-12-27): an effect met for the first time is drawn by
  one shader that reads the combiner program from a constant buffer, while
  worker threads build its own. `rc_any_check` (a CMake target) compares the two
  on random programs; change `rc_source()` and `k_rc_any` together.
- **A save cut short by quitting** (2026-12-27): closing the window at the first
  sign of a save left only `SaveMeta.xbx`. Quitting now waits until no file has
  changed for a second, 6 s at most; the same test leaves a save that loads.
- **A load that never ended** (2026-12-28), in a long session: `xbox_HeapAlloc:
  out of memory` in the log, a 4 MB buffer refused, and the loading screen stays.
  The game's arenas reserve 32 of the heap's 48 MB at start (free on the console
  until used), and freed level buffers were not joined up again in the rest.
  `RECOMP_HEAP_RECLAIM=1` is now the default. That alone only put it off to some
  1000 loads: the game's own heap grows slowly with every level (its own leak or
  ours, not looked into) and doubles its arenas. So 128 MB of address space is
  mapped, as on a development console, and the game is still told 64
  (`VEXX_MAP_64MB=1` for the old map). Pointer checks must allow for it. It may
  explain earlier reports of freezes while loading; not shown.
- **Known limit: about 7800 level loads in one session** (2026-12-28). Two copies
  hopping levels for hours crashed at 7779 and 7846 loads, both in
  `sub_00032610`: the game's list of names has 1280 slots, its code adds to it
  without a check, and some names are never let go. Nobody plays that long
  without a restart, so it is left alone. Memory peaked at 104 of 112 MB there.
- **Level titles** (2026-12-27): the F10 level select groups files by the title
  the game shows on entering them, read off the screen in tours in different
  orders. The game's text also holds an older plan of 18 levels (The Overwood,
  Temple of Nanyk ...) that matches the disc's folders, not the finished game.
  Seven files show whatever title came before (listed under Other).
- **Black screen after Quit to Menu, seen once** (2026-12-22). The fault above
  may explain it; not shown.
- **`w6_minigame_fighthar` crashes when booted directly**, 8 of 8, both
  compilers. In `sub_00164F30` the call at `0x00164FB2` goes through the object
  at `[[player+0x5C]+0x350]`, which is never created there. It is now skipped
  (`sub_00164F30_enter`): the arena stays up, with no referee and nothing to
  play. The game has referee types only for the ring and fall-away minigames.
  Not tried through a door in World 6. The other four minigames run, and the
  F10 menu lists none of them.
- **Frame pacing** (2026-12-22): a sleeping or locked display made `Present`
  block for 250 ms (4 fps); frames are paced by a timer then. Caps that divide
  the refresh rate (72 on 144 Hz) are paced by the display; not yet watched on a
  lit display.
- **Toolkit tests** (2026-12-22): all that run on Windows pass again. Six no
  longer linked or crashed because their stubs were older than our changes
  (`nv2a_vsh`, `nv2a_pb_segment`, `nv2a_pb_walk`, `apu_lifecycle`,
  `apu_monitor`, `xaudio2`), and `memory_regressions` did not know that freed
  memory rests for 10 s. `nv2a_vsh` now compares the vertex-program compiler
  with the interpreter on random programs. It found two differences, both for
  instructions no normal shader has; fixed. Not run: the SDL, POSIX and
  `d3d8_smoke` ones, which need another setup. `guest_cpu` can fail on a busy PC.
- **Linux and R36S:** built for arm64 and run in an emulated Cortex-A35 with
  drawing stubbed out; never on a device. The OpenGL ES renderer was checked on
  Windows through ANGLE. See `r36s-optimization.md`.

- **Game speed** does not depend on the frame rate: the same 1.5 s walk covers
  the same distance at 60 and at about 144 flips/s.

## What was changed

| Problem | Cause | Fix |
|---|---|---|
| Grey haze, missing lighting layers | Only stage 0 texture x vertex colour was drawn | Register combiners and four texture stages passed to the Direct3D 11 renderer, one generated shader per program |
| Slow gameplay | Vertex programs interpreted on one core | Compiled to x86-64, each distinct vertex once, spread over threads |
| Objects, textures or the screen blinking out | The push buffer ring wrap was guessed from past write positions | Follow the ring's own jump (`nv2a_pb_scan_wrap`) |
| Same, mostly in Timberdale; a freeze | The record after a stored push buffer's CALL was read as commands | `pb_call_record` |
| Fire, skylight, water and UI flickering | A stored push buffer entered by a JUMP was read as the end of the segment | `pb_jump_back` |
| Possible lost parameters | A method split across two kicks | Carry it into the next segment |
| Crash | Render surface at a garbage address | `guest_range_ok` |
| Hitch every 10 s | Toolkit status report on the drawing thread | Hourly by default (`RECOMP_PB_REPORT_MS`) |
| Flickering decals | Depth offset ignored | `depth_offset` |
| Level too bright, then objects black | Stage 3 read as white; sampled, its 4x4 white texture used border addressing with a black border | Stage 3 sampled by default; white sampler border |
| Dialog text past its box | Window clip (scissor) ignored | `window_clip` in the executor, `draw_rasterizer` in the back end |
| Black water rings, no shadows | Bump-env stages gave black; depth textures read as white | Both in the generated shaders (`nv2a_d3d11_backend.c`) |
| Glowing particles dimmed, UI draws miscoloured | G8B8 decoded as a dimmed grey; pre-transformed batches skipped the combiners | Decoded as the hardware does; combiners on every batch. `[effects]` smoke settings now only matter with the combiners off (F8) |
| Centre speech in the left speaker only, LFE in the right only | Stereo fold took even mixbins left, odd right | Speaker bins 0-5 folded as a receiver would; 5.1 output optional |

Toolkit changes live in `patches/xboxrecomp-local-changes.patch`: the diff
from upstream v0.19.0 (`e71693b`), without the generated code. The Vexx
changes are committed in the `xboxrecomp/` clone, so a plain `git diff` there
gives only the newest edits. After editing `xboxrecomp/`, regenerate it (Git
Bash, so the bytes are kept as they are):

```
cd xboxrecomp
git diff e71693b -- . ':!src/game' > ../patches/xboxrecomp-local-changes.patch
```

## Switches for debugging

| Switch | Effect |
|---|---|
| F8 in game | Combiners off or on (old renderer) |
| F9 in game | Texture stage 3 on or off (on by default) |
| `VEXX_GPU_RC=0` | Start with the combiners off |
| `VEXX_GPU_RC_T3=0` | Start with stage 3 off |
| `RECOMP_VSH_JIT=0` | Interpret vertex programs |
| `RECOMP_VSH_THREADS=1` | Transform vertices on one thread |
| `RECOMP_PB_REPORT_MS=10000` | Toolkit status report every 10 s |
| `RECOMP_FRAME_TRACE=<file>` | Log one frame's batches once that file exists |
| `RECOMP_FRAME_TRACE_RUN=N` | Trace N frames in a row each time the file appears |
| `RECOMP_FRAME_TRACE_METHODS=1` | Also log every method of a traced frame |
| `RECOMP_VBLANK_HZ=N` | Guest vblank rate, default 60 (experiment only) |
| `VEXX_GPU_SCISSOR=0` | Ignore the game's window clip (scissor) |
| `RECOMP_HEAP_RECLAIM=0` | Reuse freed heap memory the toolkit's way, which breaks it up (the old behaviour) |
| `RECOMP_CONTIG_RECLAIM=0` | Never reuse freed GPU memory (the old behaviour) |
| `VEXX_GPU_CULL=0` | OpenGL ES: draw back faces too |
| `VEXX_SHOT=<file.bmp>,N` | OpenGL ES: write a screenshot every N s |
| `RECOMP_STALL_SECS=N` | Log the game thread's call chain after N s without a frame (default 20, 0 off) |
| `RECOMP_AUDIO_SURROUND=1` | 5.1 output and surround reported to the game (`[audio] output=surround`) |

| `VEXX_FENCE_SPIN=1` | Windows: wait for graphics fences by spinning, as before |
| `VEXX_REPORT_QUIET=1` | Write the bug report without opening Explorer |
| `RECOMP_LOG_BRIEF=0` | Log every file read and every 200th draw (off by default since 2026-12-22) |
| `VEXX_GPU_ANY=0` | Windows: build each new effect's shader on the drawing thread, as before; `2` draws everything with the any-program shader |
| `RECOMP_GPU_WAKE=0` | Windows: the drawing thread polls without rest, as before |
| `VEXX_PACE_LOG=1` | Windows: where the time between frames went, once a second |
| `VEXX_LANGUAGE=<name>` | Wins over `[game] language=` |
| `VEXX_SHADER_CACHE=0` | Do not keep compiled shaders in `vexx_shaders.bin` |
| `VEXX_SAVE_DIR=<folder>` | Saves and the emulated hard disk go there: a test leaves the player's alone |
| `VEXX_BOOT_LEVEL=<path>` | Start in a level, named as in `Game.txt` (at most 47 characters). Pause and saving do not work this way |
| `VEXX_TOUR=<file>` | Go through the levels the file lists, `VEXX_TOUR_SECS` each (default 12) |

`py -3 tools/level_tour.py` runs all of that: every level, several copies of the
game at once, made-up pad input, a screenshot and frame times for each, and a
list of crashes and stalls. Give it `--exe` and `--game` if yours are elsewhere.
Close other heavy programs before believing its frame rates.

Log lines worth looking for: `[PBDIAG]` and `segment walk left guest RAM`
mean the command reader lost its place. `[PB] ring wrap` is normal.
`[GPU11] combiner program ... FAILED` means a shader did not build.
