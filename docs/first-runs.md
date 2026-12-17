# First runs: what to check and what to send back

Neither the Windows changes on `windows-perf-r36s` nor the Linux/R36S build
had been run with the game when they were written. These are the checks
that tell the most from a first run. Game files are never part of the repo:
use your own copy.

## Windows

1. Build as usual (scripts 01 to 03).
2. Start `vexx\build\Release\Vexx.exe` by double-clicking it, without
   script 04. It should reach the title screen with picture, sound and pad.
3. Play for a minute with vsync on, then close the window.
4. Keep `vexx_log.txt` from beside the exe. The useful lines:
   - `[SYS] memory ... CPUs` - the machine.
   - `[GPU11] device on ...` - the GPU and feature level.
   - `[GPU11] swap chain: ...` - should name a FLIP mode; DISCARD means the
     older presentation path was used.
   - `[GPU11] ... flips/s | draws ...` every 10 s - frame rate and where
     time goes (texture decodes, readbacks).
   - `=== CRASH` or `VEH` blocks, if it crashed.

If it stutters, try `fps_cap=0` and then `vsync=0` in
`vexx_settings.ini`, and note which felt smoother.

Widescreen: set `aspect=16:9`, start the game again and look at a round
object such as Vexx's head or a ring. If it looks squashed or stretched,
Vexx ignores the widescreen flag; say which, and go back to `4:3`.

## R36S (PortMaster)

1. Build with `r36s/build.sh` (needs the generated code and Docker).
2. Copy `r36s/dist/Vexx.sh` and `r36s/dist/vexx/` into `ports/` on the SD
   card, and your own game files into `ports/vexx/Vexx/`.
3. Start Vexx from Ports. Hold Select+Start for a second to quit.
4. Keep `ports/vexx/log.txt`. The useful lines:
   - `[SYS] ...` - kernel, memory, CPUs, SDL version, settings in effect.
   - `[GLES] Mali-G31 ...` - the GPU driver and GLES version. A failure
     here names what is missing (no GLES 3.0 means the firmware's GPU
     driver is too old or the wrong one).
   - `[GLES] display 640x480 ...` and `[INPUT] ...` - the screen, and
     whether the built-in pad is recognised as a game controller (only
     game controllers reach the game).
   - `[GLES] ready (quality ...)` - the settings in effect.
   - `[GLES] ... flips/s ... rss N MB` every 10 s - frame rate and memory.
     If the frame rate is low, set `quality=speed` in
     `ports/vexx/conf/vexx_settings.ini` and compare.
   - `Save dir:` should be `.../ports/vexx/saves`. After saving in the game
     and quitting with Select+Start, that folder should hold a `UDATA`
     folder.
5. Note which firmware is on the device (ArkOS, dArkOS, ROCKNIX, other).

If the face buttons feel swapped, say so: the mapping comes from
PortMaster's controller database and can be overridden in `Vexx.sh`.

### Which firmware

The build is a PortMaster port, so one package serves ArkOS, dArkOS and
ROCKNIX. It is built on Debian 11 so its needs stay old:

- **glibc:** 2.27 or newer for the toolkit and Vexx's own code (checked by
  linking them for arm64). ArkOS (Ubuntu 19.10, glibc 2.30) and dArkOS
  (Debian 12) both have more than that. `r36s/build.sh` prints the newest
  version the finished binary asks for.
- **SDL2:** 2.0.9 or newer (game controller rumble). Every current R36S
  firmware ships newer.
- **GLES 3.0:** from the firmware's Mali driver (ArkOS) or Mesa (dArkOS).
- **libepoxy:** used by the toolkit's GL code and not on every firmware, so
  `build.sh` copies it into `vexx/libs.aarch64/` when the binary needs it.

dArkOS is the better first test: it is still maintained and its Mesa driver
gives clearer GLES errors than the Mali blob.

### Things that can stop it on the device

- **"version `GLIBC_2.xx' not found"** in the log: the firmware is older
  than the build image. Tell me the firmware, and the image can move to an
  older base.
- **Black screen, log ends after `[GLES] ready`**: the game is running but
  nothing has been presented yet; wait 30 s, then send the log.
- **Very low flips/s**: expected at first on a 1.3 GHz Cortex-A35; the
  stats line shows whether texture decoding, readbacks or the game code
  itself is the cost.
