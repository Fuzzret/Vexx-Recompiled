# Status and where to resume

Notes from the graphics and performance work on the Windows build
(December 2026). Test machine: ThinkPad with an NVS 5400M, 8 logical CPUs.

## Next step

Find out why some objects draw black when texture stage 3 is on.

1. Build, run `04 run the game.ps1`, go to the bright spot near the start of
   Timberdale.
2. Press **F9** (stage 3 on). Wait a few seconds and look around so the
   black objects are on screen.
3. Close the game and read the `[S3]` lines in
   `vexx\build\Release\vexx_stderr.txt`. Each launch overwrites that file.

The `[S3]` log (`log_stage3` in `vexx/src/nv2a_d3d11_backend.c`) has been
built but **not yet run**. It records, for each distinct texture and combiner
program on stage 3: the texture, its wrap mode, whether it is a render
target, the first vertex's stage 3 coordinates and colours.

What is known:

- With stage 3 on, the level looks right: proper shading, orange sky, natural
  rock. Vexx, the bridge, trees, near floating rocks and lamp posts turn
  solid black.
- With stage 3 off (the default, reads as white), everything draws but the
  level is far too bright.
- The world programs compute `2 * (t0 * v0 * lerp(1, t3, v1.a) + t1 * t0.a * c0)`,
  so a black `t3` zeroes the lighting.
- One `t3` seen in the first level was a 4x4 white texture, so check the wrap
  mode and coordinates as well as the texture contents.

## Other open items

- **Paintings and fire flickering** (starting room of Timberdale). Depth
  offset was added afterwards and the game does use it (factor -0.25, units
  -1). Not yet confirmed by play.
- **60 fps is not reached.** Heavy scenes near the start of the tutorial ran
  at about 37-40 flips/s (from about 10), lighter ones at 55-60. Likely next
  steps: run vertex programs on the graphics card, and let the game run ahead
  of the renderer.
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
| F9 in game | Texture stage 3 on or off |
| `VEXX_GPU_RC=0` | Start with the combiners off |
| `VEXX_GPU_RC_T3=1` | Start with stage 3 on |
| `RECOMP_VSH_JIT=0` | Interpret vertex programs |
| `RECOMP_VSH_THREADS=1` | Transform vertices on one thread |
| `RECOMP_PB_REPORT_MS=10000` | Toolkit status report every 10 s |
| `RECOMP_FRAME_TRACE=<file>` | Log one frame's batches once that file exists |

Log lines worth looking for: `[PBDIAG]` and `segment walk left guest RAM`
mean the command reader lost its place. `[PB] ring wrap` is normal.
`[GPU11] combiner program ... FAILED` means a shader did not build.
