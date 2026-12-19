# Status and where to resume

Notes from the graphics and performance work on the Windows build
(December 2026). Test machine: ThinkPad with an NVS 5400M, 8 logical CPUs.

## Next step

Find out why, in Timberdale's starting room, the fire, skylight, parts of the
UI and the water blink on and off. **The original game does not flicker**, so
this is an emulation fault, not the game's own behaviour.

What traces of consecutive frames showed (`RECOMP_FRAME_TRACE_RUN=60`, with
`RECOMP_FRAME_TRACE` and optionally `RECOMP_FRAME_TRACE_METHODS`):

- It is a **strict alternation, every other frame**. Odd frames are full
  (79-86 draws: the 1024x512 render-to-texture pass and what samples it, quads
  on 128x128 textures, the additive particle quads, the UI). Even frames are
  reduced (64-76 draws) without those. Each frame has one `FLIP_STALL` and one
  kick. A bare frame now and then shifts the phase.
- The missing draws are **not in the method stream** of the reduced frames:
  every `BEGIN`/`END` pair issued is executed. The game does not issue them,
  so the reader and back end are not dropping them.
- The two frame kinds use alternate dynamic vertex buffer slots
  (`024E0000` and `024E4000`).
- No fence or semaphore methods (`0x01A4`, `0x1D6C`, `0x1D70`) appear in any
  traced frame, and no occlusion-query methods (`0x17C8`, `0x17CC`, `0x17D0`).

Ruled out (each tried, the flicker stayed):

- Reader errors: no `[PBDIAG]`, no desync, no mid-range JUMP (a change to
  follow forward jumps never fired), stored-buffer CALLs are rare and valid.
- Depth precision: scaling the depth offset 8x changed nothing.
- Frame time: `fps_cap=30` (steady 30 flips/s), `resolution_scale=1` (about
  57 flips/s, still short of 60, so CPU-bound) and a 40 Hz guest vblank
  (`RECOMP_VBLANK_HZ=40`) all left the flicker the same.
- Core count: restricting the game to 2 cores changed nothing. 1 core froze the
  game on the title screen.
- Clock resolution: guest time is the host performance counter scaled to
  733 MHz, not a coarse tick.
- Flip pacing: `RECOMP_FLIP_PACING` is off by default.

Not yet tried:

- The display field state. D3D's vblank ISR stores a field value that the game
  reads (`GetDisplayFieldStatus`); the emulated field pin follows the parity of
  the vblank count (see `xbox_PortIn` in `kernel_hal.c`). An odd/even
  alternation could come from there. Find where the game reads it and whether
  it ties to the alternation.
- What else the game reads before choosing what to draw: input, memory the
  runtime fills in, other kernel calls.
- Game threads racing. A guest crash in `sub_001B1A20` (a list walk through the
  garbage pointer `0xFE000198`, reached from `0x001B572F`) hit 2 of 5 runs and
  may share a cause.

## Other open items

- **Paintings and fire flickering** (starting room of Timberdale). Depth
  offset was added afterwards and the game does use it (factor -0.25, units
  -1). Not yet confirmed by play.
- **60 fps is not reached.** Heavy scenes near the start of the tutorial ran
  at about 37-40 flips/s (from about 10), lighter ones at 55-60. Likely next
  steps: run vertex programs on the graphics card, and let the game run ahead
  of the renderer.
- **Intermittent crash** in `sub_001B1A20+0x9B` (guest, reached from a list walk at
  `0x001B572F`): an AddRef-style call gets `0xFE000198`. About 2 in 5 runs, during
  loading or the menus.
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
| Possible lost parameters | A method split across two kicks | Carry it into the next segment |
| Crash | Render surface at a garbage address | `guest_range_ok` |
| Hitch every 10 s | Toolkit status report on the drawing thread | Hourly by default (`RECOMP_PB_REPORT_MS`) |
| Flickering decals | Depth offset ignored | `depth_offset` |
| Level too bright, then objects black | Stage 3 read as white; sampled, its 4x4 white texture used border addressing with a black border | Stage 3 sampled by default; white sampler border |

Toolkit changes live in `patches/xboxrecomp-local-changes.patch`. After
editing `xboxrecomp/`, regenerate it:

```
cd xboxrecomp
git diff > ../patches/xboxrecomp-local-changes.patch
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

Log lines worth looking for: `[PBDIAG]` and `segment walk left guest RAM`
mean the command reader lost its place. `[PB] ring wrap` is normal.
`[GPU11] combiner program ... FAILED` means a shader did not build.
