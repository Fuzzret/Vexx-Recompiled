# Status and where to resume

Notes from the graphics and performance work on the Windows build
(December 2026). Test machine: ThinkPad with an NVS 5400M, 8 logical CPUs.

## Next step

Run it on a real R36S and with a real controller; see
[recommendations.md](recommendations.md).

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
- **Not modelled:** dot-product texture modes and cube maps (sampled as 2D);
  no level uses either in the first seconds after loading. Bump-env, shadow
  maps and the game's own mip levels are done.
- **Black screen after Quit to Menu, seen once** (2026-12-22), at the save
  check after the title, in a build that reused all freed memory at once
  (`RECOMP_HEAP_RECLAIM`). The same build crashed once while loading `ac3`, on
  a stale texture number. The current build reuses only contiguous memory and
  leaves freed pages alone for 10 s (`RECOMP_CONTIG_REST_MS`); neither has come
  back in 41 level jumps and 16 quits, which is not proof.
- **`w6_minigame_fighthar` crashes when booted directly** (null object in
  `sub_00164F30`): the arena expects a match set up from the menu. Not tried
  through the menu.
- **`tests/nv2a_vsh` does not link**: its decoded test calls
  `vsh_run_fields` / `vsh_run_decoded`, which the interpreter no longer has
  since the v0.19 merge. The other graphics and interrupt tests pass.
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
| `RECOMP_CONTIG_RECLAIM=0` | Never reuse freed GPU memory (the old behaviour) |
| `VEXX_GPU_CULL=0` | OpenGL ES: draw back faces too |
| `VEXX_SHOT=<file.bmp>,N` | OpenGL ES: write a screenshot every N s |
| `RECOMP_STALL_SECS=N` | Log the game thread's call chain after N s without a frame (default 20, 0 off) |
| `RECOMP_AUDIO_SURROUND=1` | 5.1 output and surround reported to the game (`[audio] output=surround`) |

To start in any level, copy the game folder and overwrite the string
`$\Data\Levels\frontend\MemoryCard\Begin\Begin.atr` in the copy's `default.xbe`
with `$\` and a path from `Game.txt` (zero-terminated, no longer than the
original), then point `VEXX_GAME_DIR` at it. Pause does not work this way.

Log lines worth looking for: `[PBDIAG]` and `segment walk left guest RAM`
mean the command reader lost its place. `[PB] ring wrap` is normal.
`[GPU11] combiner program ... FAILED` means a shader did not build.
