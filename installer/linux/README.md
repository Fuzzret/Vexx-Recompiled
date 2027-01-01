# Vexx on Linux and the Steam Deck

`VexxSetup-Linux.run` builds the game on your own PC from your own disc image.
It needs no root and no development packages.

**This is new.** Under Windows' WSL (Fedora) the game starts, reads a
controller, starts a new game, saves and loads; on a bare Debian 11 system it
installs and starts; on a bare Arch system (software rendering) it reaches the
menus. It has not been played through, or tried on a Steam Deck
or a real Linux desktop. Please report what happens.

## What you need

- A 64-bit x86 PC with Linux: glibc 2.28 or newer (any distribution from about
  2019 on).
- Your own Vexx **Xbox** disc image (`.iso`), North American or European.
- 3.5 GB free while installing.
- SDL2 and OpenGL ES 3.0. Most desktops have them; the installer says which
  command to run if one is missing.

## Installing

1. Download `VexxSetup-Linux.run` from the
   [releases page](https://github.com/Fuzzret/Vexx-Recompiled/releases).
2. In a terminal, in the folder you downloaded it to:

   ```
   sh VexxSetup-Linux.run
   ```

3. Choose your `.iso` when asked (or give it on the command line). Building
   takes a few minutes.
4. Start **Vexx** from your applications menu.

On a Steam Deck, do this in Desktop Mode. To have it in Gaming Mode, add
`~/.local/share/vexx-recompiled/vexx.sh` to Steam as a non-Steam game.

## Updating

When the game starts, it looks on GitHub for a newer version, at most once a
day, and asks before installing it (an unanswered question goes away after two
minutes and the game starts). An update rebuilds the game from the files
already installed, so you do not need the disc image again. Saves and settings
are kept. If an update fails, the version you had still works. The check needs `python3` on the PC,
which nearly every distribution has.

- Look now: `python3 ~/.local/share/vexx-recompiled/updater.py`
- Never look: set `updates=off` in `updater.conf`, in the same folder.

The check sends GitHub an ordinary request for the list of releases, and
nothing about you or your PC beyond what any web request carries. Every
download is checked against the hash GitHub holds for it before it runs.

You can also update by hand: download the newer installer and run it. Without a
disc image it updates the copy you have.

## Files

Everything is in `~/.local/share/vexx-recompiled/`:

| | |
|---|---|
| `vexx.sh` | Starts the game |
| `vexx_settings.ini` | Settings (below) |
| `saves/` | Saved games |
| `vexx_log.txt` | The last run's log |
| `uninstall.sh` | Removes the game; saves and settings stay |

`--dir FOLDER` installs somewhere else. `--help` lists the other options.

## Playing

A controller works as on the Xbox. The keyboard plays too: Enter = Start,
Z/X/C/V = A/B/X/Y, WASD and IJKL the sticks, arrows the D-pad. Hold
**Back+Start** for a second to quit, or close the window. F11 or Alt+Enter
toggles fullscreen.

**Click both sticks together** (or press F10) for the settings menu: picture
quality and resolution, aspect ratio, texture filtering, VSync, frame rate cap,
fullscreen, sound volume, sound in the background (off by default: another
window in front mutes the game), language, level select (once a game is loaded or
started) and quit. The D-pad or left stick chooses
and changes, B goes back. The game gets no input while it is open.

The frame rate never goes above 240: much faster, the game can stay black after
the title screen.

The same settings are in `vexx_settings.ini`. `quality` is `speed`, `balanced`
or `quality`; `resolution_scale` 1 to 4; `aspect` `4:3`, `16:9` or `stretch`;
`[game] language=` English, French, German, Spanish or Italian. Keys are
rebound there too, in `[keys]`, as in the
[main README](../../README.md#pc-controls).

## If something goes wrong

Open an [issue](https://github.com/Fuzzret/Vexx-Recompiled/issues) with your
distribution, graphics card, controller and what you saw. Attach
`vexx_log.txt` from the folder above; for a failed installation,
`~/.cache/vexx-recompiled-setup.log`. Both contain folder paths with your user
name, so look through them first.

## Building the installer

On x86-64 Linux (WSL will do), with git, CMake, Ninja, xz and a clone of
XboxRecomp in `xboxrecomp/`:

    python3 installer/build_linux.py --version v0.1.0-beta.8

The result is `installer/dist/VexxSetup-Linux.run`. On WSL set
`VEXX_BUILD=$HOME/vexx-build`: building on the Windows drive is very slow.
The version is what the updater compares, so it must be the release's tag, and
the release asset must keep the name `VexxSetup-Linux.run`.

| File | Purpose |
|---|---|
| `../build_linux.py` | Puts the payload together: Zig (the compiler), Python, capstone, the translator and the compiled runtime |
| `header.sh` | The top of the `.run` file: unpacks and starts `setup.py` |
| `setup.py` | Dialogs, progress, launcher, menu entry, uninstaller |
| `updater.py` | The update check and update |
| `../recompile.py` | ISO -> game files -> C -> `vexx-game`, shared with the Windows setup |

For testing the updater, `VEXX_UPDATE_API` names another address for the list
of releases.
