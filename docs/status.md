# Status and where to resume

Notes from the graphics and performance work on the Windows build
(December 2026). Test machine: ThinkPad with an NVS 5400M, 8 logical CPUs.

## Next step

Take the next open item below.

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
| Game sometimes crashes when loading | The 2026-12-21 log shows a **freeze**, not a crash: hub -> `sundial1`, no frame again, no crash report. The stall reporter now logs the game thread's call chain after 20 s without a frame (`[STALL]`); needs that log from the next freeze |
| Quit to Menu does nothing | Not reproduced; needs where it was tried and the log |
| Water particles on the UI are black | Needs a screenshot. Suspect: G8B8 particles on pre-transformed (UI) draws, which skip the combiners and get the dimmed `[effects]` grey |
| Hub doors open but their texture stays | Needs a screenshot |

## Other open items

- **Painting depth fighting** (starting room of Timberdale). Depth offset was
  added and the game does use it (factor -0.25, units -1). Not yet confirmed by
  play.
- **60 fps is not reached.** Heavy scenes near the start of the tutorial ran
  at about 37-40 flips/s (from about 10), lighter ones at 55-60. Likely next
  steps: run vertex programs on the graphics card, and let the game run ahead
  of the renderer.
- **Intermittent crash in DirectSound's DoWork** (`sub_001B56DE` list walk):
  two causes. (1) The game's worker thread calls a method that increments
  `[edi+4]` with `edi` = an imported kernel address (`0xFE000198`); on the
  console that is harmless, here it was unmapped. A zeroed page now backs
  `0xFE000000` (`main.c`). (2) A race: the game thread frees a stream while
  DoWork still has it queued (garbage links, crash in `sub_001B17C0`).
  `RECOMP_GUEST_CPUS=one` is now the default: 12 clean 45 s starts in a row,
  against about 1 crash in 5 before. Not yet confirmed over long play in
  Timberdale; if it still crashes there, try `RECOMP_GUEST_LOCK=1`.
- **A freeze with VSync off**, cause unknown, and one crash in the game's
  sound code in the same mode. Keep `vsync=1`.
- **Not modelled:** bump-env and dot-product texture modes, cube maps
  (sampled as 2D), depth textures (read as white). Pre-transformed batches
  still draw as stage 0 x vertex colour.
- **Mipmaps** stored by the game are ignored, so distant DXT textures may
  shimmer.
- **Linux and R36S:** the OpenGL ES renderer is unchanged and nothing here
  has been compiled on Linux. See `r36s-optimization.md`.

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
| `RECOMP_STALL_SECS=N` | Log the game thread's call chain after N s without a frame (default 20, 0 off) |
| `RECOMP_AUDIO_SURROUND=1` | 5.1 output and surround reported to the game (`[audio] output=surround`) |

Log lines worth looking for: `[PBDIAG]` and `segment walk left guest RAM`
mean the command reader lost its place. `[PB] ring wrap` is normal.
`[GPU11] combiner program ... FAILED` means a shader did not build.
