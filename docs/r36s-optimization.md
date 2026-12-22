# R36S optimisation notes

**Status (2026-12-22):** nothing here has been measured on an R36S. The arm64
program was run in an emulated Cortex-A35 (QEMU) with the drawing stubbed out,
which is only good for comparing one build with another. Whether the game
reaches a playable speed on the device is still unknown.

Target: RK3326 (4x Cortex-A35, about 1.3 GHz), Mali-G31, 1 GB RAM shared with
the GPU, 640x480 screen.

## Done

| Area | Change |
|---|---|
| Generated code | `tools/optimize_gen.py` writes `gen_opt` from `gen`: x87 stack in locals, compares in one step, small displacements in the load itself, device registers without traps |
| arm64 code | Guest registers and the guest base live in fixed host registers (x19 to x27) |
| Drawing | Vertex programs and register combiners run as GLSL shaders, not on the CPU |
| Command reading | Constants, programs and NOPs are handled in bulk |
| Triangles | Back faces culled by the GPU (`VEXX_GPU_CULL=0` turns it off) |
| Sound | Simple positional sound by default (`RECOMP_APU_HRTF=simple`), cheaper resampling and mixing; about half a core in the emulator |
| Waiting | GPU fences and idle threads sleep instead of spinning |
| Log | Brief by default (`RECOMP_LOG_BRIEF=0` for everything) |
| Clocks | `Vexx.sh` asks for full CPU and GPU clocks and restores them on exit (`VEXX_GOVERNOR=0` leaves them alone) |
| Memory | About 100 MB resident in the emulator; freed GPU memory is used again |

In the emulator the game thread's profile is flat: its largest function takes
about 5%. No single hot spot is left to fix there.

## Measure on the device

Build with `r36s/build.sh`, play a few minutes, and read the
`[GLES] ... flips/s` lines in `ports/vexx/log.txt` (every 10 s).

- Set `quality=speed` (320x240) and compare. If the frame rate barely moves,
  the limit is the CPU, not the GPU.
- `tex decodes ... ms` and `readbacks ... ms` are milliseconds per 10 s.
  Above about 1000 is worth attacking.
- A rising `evicted` count means the texture budget (`VEXX_TEX_BUDGET_MB`,
  default 96) is too small.
- `perf record` shows how the time splits between game code, the command
  reader, sound and the GL driver.

## Left to try, once there is a measurement

- **CPU-bound:** `fps_cap=30` for steady pacing; profile-guided and link-time
  optimisation; the method range checks in `nv2a_pb_exec_method`.
- **GPU-bound:** `quality=speed`; a one-texture path in place of the combiners;
  `mediump` colour arithmetic.
- **Memory or bandwidth:** DXT1 as RGB5_A1 and DXT3/5 as RGBA4 (Mali has no
  S3TC), at some cost in banding; `glInvalidateFramebuffer` on finished depth.
- **Hitches:** cache linked shaders with `glGetProgramBinary`.
