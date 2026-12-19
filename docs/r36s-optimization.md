# R36S optimisation notes

**Status:** nothing here has been measured on an R36S. The items come from
reading the code and from runs of the Windows build. Measure on the device
before and after each change.

Target: RK3326 (4x Cortex-A35, about 1.3 GHz), Mali-G31, 1 GB RAM shared
with the GPU, 640x480 screen.

## For scale

A heavy first-level scene on the Windows build is about 180 draws and 16,000
triangles per frame. On a laptop (NVS 5400M) it ran at roughly 11 flips/s in
its slowest stretches, so expect the R36S to be much slower until the CPU
work below is reduced.

## 1. Measure first

Build, run for a few minutes, and read the `[GLES] ... flips/s` lines in
`ports/vexx/log.txt` (every 10 s).

- Set `quality=speed` (320x240) and compare. If the frame rate barely moves,
  the limit is the CPU, not the GPU.
- `tex decodes ... ms` and `readbacks ... ms` are milliseconds per 10 s.
  Above about 1000 is worth attacking.
- A rising `evicted` count means the texture budget
  (`VEXX_TEX_BUDGET_MB`, default 96) is too small.

## 2. Cheap things to try

| Change | Where | Note |
|---|---|---|
| Cut logging | `[READ]`, `[FILE]`, `[PATH]` lines in `kernel_bridge.c` and `kernel_path.c` | `Vexx.sh` pipes the log through `tee` to the SD card, and streaming prints a line per read. Put these behind a variable. |
| `VEXX_GEN_OPT=-O2 r36s/build.sh` | build | The default is `-O1` to save build time. |
| Link-time optimisation | `vexx/CMakeLists.txt` | Needs a lot of memory on the build machine. |
| Profile-guided optimisation | build | Needs a profiling run on an arm64 device. |
| `quality=speed` | `vexx_settings.ini` | Quarter of the pixel work. |
| `fps_cap=30` | `vexx_settings.ini` | Steadier pacing if 60 is out of reach. |
| `performance` CPU governor | `Vexx.sh` | Check what the firmware already does, and restore it on exit. Costs battery. |

## 3. CPU (likely the main limit)

- **Vertex programs are interpreted** on arm64 (`nv2a_vsh_interp.c`). The
  native compiler added for Windows is x86-64 only, and the threading is
  Windows only; decoding once and transforming each vertex once do apply.
  Translating each program to a GLSL vertex shader moves this to the GPU. It
  is probably the largest win and also the largest job, because the executor
  also clips at the near plane on the CPU. A smaller step is translating the
  programs to C, or using NEON for the vector operations.
- **Profile before choosing.** `perf record` on the device shows the split
  between recompiled game code, the interpreter and the GL driver. The build
  keeps symbol names (`-g1`).
- **Backend vertices grew.** Passing the register combiner inputs raised
  `Nv2aVertex` from 28 to 100 bytes (about 5.5 MB to 20 MB for the batch
  buffer), and the GLES renderer does not read the new fields yet. Until it
  does, leave them out of the Linux build with a compile-time switch in
  `nv2a_backend.h` and `backend_from_xf()`. That also skips the fog
  calculation and copy for every vertex.

## 4. GPU and memory

- **Textures are RGBA8, including DXT ones** (Mali has no S3TC). Uploading
  DXT1 as RGB5_A1 and DXT3/5 as RGBA4 halves memory and bandwidth, at some
  cost in colour banding. Transcoding to ETC2 is smaller still but costs CPU
  time on every change.
- **State changes.** `be_draw` sets the program and uniforms for every draw.
  Skip values that have not changed.
- **Readbacks** stall the tile-based GPU. Keep sampling render targets
  directly, and look at any `readbacks` count that stays above zero.
- **Discard depth** (`glInvalidateFramebuffer`) once a frame is finished, if
  the game never reads it back. This saves tile writeback.

## 5. Rendering accuracy, which costs speed

The GLES renderer still draws stage 0 texture times vertex colour. The
Direct3D 11 renderer now runs the register combiners (`be_draw_rc` in
`nv2a_d3d11_backend.c`), so porting it will fix the look and slow it down.

- World programs use up to 8 combiner stages and 3 or 4 textures per pixel,
  which is heavy for a Mali-G31.
- Generate one shader per program, as on D3D11. Do not interpret the combiner
  words in the shader.
- Compile the programs while loading, or cache them with
  `glGetProgramBinary`, to avoid hitches.
- Use `mediump` for colour arithmetic. Combiner values stay within -1 to 1
  before output scaling. Keep texture coordinates `highp`.
- Offer a setting that keeps the current one-texture path for speed.
- Carry over from the D3D11 renderer: stage 3 is a 4x4 white texture addressed
  with BORDER at coordinates far outside 0-1, so its border colour must be white
  (the game's own border colour is not tracked). A black border zeroes the
  world lighting and turns objects black (see `status.md`).

## Suggested order

1. Get a device log and run the `quality=speed` comparison.
2. Cut logging and drop the unused vertex fields.
3. Profile with `perf`.
4. Then choose between vertex shader translation (CPU-bound) and texture
   formats (GPU- or memory-bound).
5. Port the combiners last, behind a setting.
