# Vexx Recompiled

A static recompilation port of the original Xbox game **Vexx** (Acclaim, 2003), built with [XboxRecomp](https://github.com/sp00nznet/xboxrecomp).

> **No game assets or binaries are included.** You must supply your own legally obtained copy of the game (`default.xbe` and data files).

Two releases are supported: the North American and the European Xbox disc.
The installers (`VexxSetup.exe`, `VexxSetup-Linux.run` and
`VexxR36SBuilder.exe`) tell them apart themselves. The
European one has French, German, Spanish and Italian cutscenes, which follow the
language setting. The PlayStation 2 and GameCube versions will not work.

## Layout

| Path | Purpose |
|------|---------|
| `vexx/` | The game project: CMake build, `main.c` (Windows) and `main_posix.c` (Linux), hand-written recompiled functions (`recomp_manual.c`), NV2A renderers for Direct3D 11 (Windows) and OpenGL ES 3.0 (Linux) |
| `installer/` | `VexxSetup.exe` and `VexxSetup-Linux.run`: install the game on Windows or Linux from a disc image alone |
| `r36s/` | R36S / PortMaster build: Docker cross-build image, build script, launcher |
| `patches/` | Local changes to XboxRecomp (apply to the upstream commit noted below) |
| `01`–`04 *.ps1` | Setup, disassemble/recompile, build, and run scripts |
| `xboxrecomp/` | *Not tracked.* Cloned by script 01 |

`vexx/src/recomp/gen/` (generated C) is not tracked; regenerate it with script 02.

## Installing on Windows

`VexxSetup.exe` needs only your own disc image: choose the `.iso`, press
Install, and it builds the game on your PC. See
[installer/README.md](installer/README.md), also for how to build the setup.

## Installing on Linux and the Steam Deck

`VexxSetup-Linux.run` does the same on x86-64 Linux: `sh VexxSetup-Linux.run`,
choose the `.iso`, and start **Vexx** from your applications menu. It looks for
newer versions when the game starts and asks before installing one. It is new
and little tested: see [installer/linux/README.md](installer/linux/README.md).

## Building

1. Run `01 xboxrecomp setup.ps1` to clone XboxRecomp next to `vexx/`.
2. Check out upstream commit `e71693bb389e604cefd2f39dc35cc18b1a8ff5c2` and apply the patch:
   ```
   cd xboxrecomp
   git checkout e71693bb389e604cefd2f39dc35cc18b1a8ff5c2
   git apply ../patches/xboxrecomp-local-changes.patch
   ```
The numbered scripts build the North American release only. The sources hold its
addresses; `installer/retarget.py` rewrites them for another release from the
table in `installer/releases/`.

3. Put your game files in `xboxrecomp/game_files/` (`default.xbe`, `supertree*.tre`, `data/`).
4. Run `02 disassembly and recompilation.ps1` (a few minutes; it takes the
   v0.16 translator from the clone's history into `translator-v0.16/`), then `03 build the exe.ps1`, then `04 run the game.ps1`.

Requirements: Python 3 with capstone (`py -3 -m pip install capstone`), git, CMake, Visual Studio (MSVC) on Windows.

The game starts with the settings it needs (GPU command execution, paced
vblank, sound, USB pad, keyboard) even without script 04, so it can be
launched by double-clicking. Anything set in the environment still wins, and
`VEXX_NO_DEFAULTS=1` turns the defaults off.

## PC controls

The keyboard plays as an Xbox pad on port 1, and a real pad works at the same
time. Defaults: Enter = Start, Backspace = Back, Z/X/C/V = A/B/X/Y, Q/E =
White/Black, 1/3 = triggers, WASD = left stick, IJKL = right stick, arrows =
D-pad, Shift/Ctrl = stick clicks. F11 or Alt+Enter toggles fullscreen.

F10 opens the settings menu: graphics (with anti-aliasing, widescreen and a
frame rate cap, which offers half your display's rate), sound volume, stereo or surround 5.1 output and the game's language (both apply
at the next start) and
**Quit to desktop** (press Enter twice). Changes apply at once and are saved
to the ini.

With a controller, **click both sticks together** to open or close it. The
D-pad or left stick moves and changes, A chooses, B goes back, the shoulder
buttons page through long lists, X clears a binding and Start closes. The game
gets nothing from the controller while the menu is open, or while another
window has the focus. Its pages:

- **Keyboard controls**: Enter sets a control's key (press the new key or
  mouse button), Right adds another key, Del clears it.
- **Controller controls**: Enter, then press the button that should do that
  job; Left/Right pick it from the menu, Del puts the default back. Also
  inverted sticks, rumble on or off, and a rumble test.
- **Level select**: goes to any level. Load a saved game or
  start a new one first; it changes level inside that game. Levels are grouped
  by the title the game shows for them.

Everything is in `vexx_settings.ini` beside `Vexx.exe` (written with the
defaults on first run, and added to an older file at the next start):

```
; Up to four keys or mouse buttons per control, comma separated; "none" unbinds.
; A comment must be on its own line.
[keys]
a=Z, Space
start=Enter
left_stick_up=W, Up
right_trigger=Mouse1
left_thumb=none
; round: two stick keys at once is no faster than one. full: the old behaviour.
diagonal=round

[mouse]
; look=1 makes the mouse move the camera (right stick); toggle frees / grabs it.
look=1
sensitivity=100
invert_y=0
toggle=F7

; For a real pad:
[controls]
remap=a=b,b=a
invert=right_y

; language of the text and menus: english, french, german, spanish or italian.
; Read at start. Cutscenes follow it with the European disc only.
[game]
language=english
; while another window is in front: play, mute or pause
background=mute

; volume: 0-100. output: stereo or surround (5.1; read at start).
[audio]
volume=100
output=stereo
```

Controls: `dpad_up dpad_down dpad_left dpad_right start back left_thumb
right_thumb a b x y black white left_trigger right_trigger left_stick_up/down/
left/right right_stick_up/down/left/right`. Keys: `A`-`Z`, `0`-`9`, `F1`-`F12`,
`Numpad0`-`9`, `Space`, `Enter`, `Backspace`, `Tab`, `Escape`, `Up`/`Down`/
`Left`/`Right`, `Shift`/`LShift`/`RShift` (also Ctrl, Alt), punctuation names
such as `Comma` or `Semicolon`, and `Mouse1`-`Mouse5`. A name the game does
not understand is reported in `vexx_log.txt` (`vexx_stderr.txt` beside the program
when started with script `04`). The window must have focus;
the mouse is only captured while it does. The same bindings can be set with
environment variables, e.g. `RECOMP_KEY_A="Space"`, which win over the ini at start (a
change made in the F10 menu replaces them for that run).
The Linux build reads the same `[keys]` section of its ini, and `language=` in
`[game]`. Its settings menu (both sticks clicked, or F10) does not rebind
controls, so edit the file for those.

## If something goes wrong (Windows)

In the F10 menu choose **Make a bug report file**, right after the trouble or
after starting the game again. It writes `vexx_bug_report.txt` beside
`Vexx.exe` and shows it: the PC, the settings and both logs, with Windows user
names in paths blanked. Read it, then attach it to an issue. Nothing is sent by
itself. After a crash the game writes the same file and says so.

If the game will not start at all, send `vexx_log.txt` (the current run) and
`vexx_log_previous.txt` (the one before) from the same folder; names are not
blanked in these. `vexx_shaders.bin` there only keeps compiled shaders between
runs and can be deleted at any time.

## Testing

`py -3 tools/level_tour.py` goes through every level in several copies of the
game at once, with made-up pad input, and lists crashes and stalls, with a
screenshot and frame times for each level. It uses its own save folders. See
[docs/status.md](docs/status.md) for the debugging switches.

## Linux and the R36S (work in progress)

The same generated code builds for Linux, rendering through OpenGL ES 3.0 on
SDL2 (`vexx/src/nv2a_gles_backend.c`). Players need only the installer above;
to build from a repository on a Linux PC:

```
cmake -S vexx -B vexx/build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build vexx/build-linux
```

Needs SDL2, libepoxy, OpenGL ES and OpenSSL development packages.

**R36S owners need none of this:** `VexxR36SBuilder.exe` builds the port from
your disc image on a Windows PC and writes it to the SD card. Step by step:
[r36s/README.md](r36s/README.md).

From a repository, `r36s/build.sh` does the same build in a Docker image and
lays out a PortMaster folder in `r36s/dist/`. Settings are in
`ports/vexx/conf/vexx_settings.ini`, saves in `ports/vexx/saves/`, and holding
Select+Start for a second quits.

Ideas for making it faster on the device are in
[docs/r36s-optimization.md](docs/r36s-optimization.md). Open problems and where to
resume are in [docs/status.md](docs/status.md).

### Releases

Tagging a version (`v0.1.0`) builds a draft release with the R36S
PortMaster kit: launcher, readmes and the libraries some firmware lacks.
It never holds game files or the game program, because the program is made
from code generated from the game. `VexxSetup.exe` (Windows) and
`VexxSetup-Linux.run` (Linux) and `VexxR36SBuilder.exe` (R36S) make it on the
player's PC from their own disc. The `.exe` files are built with
`installer/build_installer.py`, the `.run` with `installer/build_linux.py`, and
all are added to the draft by hand; they hold no game code either.

### Widescreen

`aspect` in `vexx_settings.ini` is `4:3` (default), `16:9` or `stretch`. The
game itself only draws 4:3. For the other two its cameras are widened, so you
see more of the level at the sides, and flat things (menus, HUD, text,
movies) are kept in shape in the middle. `stretch` fits the window, up to
twice as wide as 4:3. It can be changed while playing, in the F10
menu (Linux and R36S: the settings menu, both stick clicks or F10). Not tried
on the handheld itself.

### R36S status

This has not run on a device yet, only in an emulator that says nothing about
real speed. How fast the recompiled code runs on the
R36S's Cortex-A35 cores is not known until it is tried.

## Screenshots

_Screenshots coming soon._

<!-- Add images to docs/screenshots/ and reference them like this:
![Title screen](docs/screenshots/title.png)
![Gameplay](docs/screenshots/gameplay.png)
-->

## Status

Work in progress. On Windows the game starts, saves and loads, and every level
of the six worlds loads and runs in the level tour; it has not been played
through from start to finish. Known problems are in
[docs/status.md](docs/status.md).

## Legal

This project is not affiliated with or endorsed by the original developers or publishers. Vexx is a trademark of its respective owners.

## Third-party

- [XboxRecomp](https://github.com/sp00nznet/xboxrecomp) is MIT licensed, Copyright (c) 2026 sp00nz. The file in `patches/` contains small modifications to it and is distributed under the same MIT terms.


## License

MIT, see [LICENSE](LICENSE). This covers the code in this repository only, not the game or its assets.

