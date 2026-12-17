# Vexx Recompiled

A static recompilation port of the original Xbox game **Vexx** (Acclaim, 2003), built with [XboxRecomp](https://github.com/sp00nznet/xboxrecomp).

> **No game assets or binaries are included.** You must supply your own legally obtained copy of the game (`default.xbe` and data files).

## Layout

| Path | Purpose |
|------|---------|
| `vexx/` | The game project: CMake build, `main.c`, hand-written recompiled functions (`recomp_manual.c`), NV2A D3D11 backend |
| `patches/` | Local changes to XboxRecomp (apply to the upstream commit noted below) |
| `01`–`04 *.ps1` | Setup, disassemble/recompile, build, and run scripts |
| `xboxrecomp/` | *Not tracked.* Cloned by script 01 |

`vexx/src/recomp/gen/` (generated C) is not tracked; regenerate it with script 02.

## Building

1. Run `01 xboxrecomp setup.ps1` to clone XboxRecomp next to `vexx/`.
2. Check out upstream commit `f0f8a461496a4f23d9b0aeaa284b8d70ba7ab82b` and apply the patch:
   ```
   cd xboxrecomp
   git checkout f0f8a461496a4f23d9b0aeaa284b8d70ba7ab82b
   git apply ../patches/xboxrecomp-local-changes.patch
   ```
3. Put your game files in `xboxrecomp/game_files/` (`default.xbe`, `supertree*.tre`, `data/`).
4. Run `02 disassembly and recompilation.ps1`, then `03 build the exe.ps1`, then `04 run the game.ps1`.

Requirements: Python 3, CMake, Visual Studio (MSVC) on Windows.

## Screenshots

_Screenshots coming soon._

<!-- Add images to docs/screenshots/ and reference them like this:
![Title screen](docs/screenshots/title.png)
![Gameplay](docs/screenshots/gameplay.png)
-->

## Status

Work in progress.

## Legal

This project is not affiliated with or endorsed by the original developers or publishers. Vexx is a trademark of its respective owners.

## Third-party

- [XboxRecomp](https://github.com/sp00nznet/xboxrecomp) is MIT licensed, Copyright (c) 2026 sp00nz. The file in `patches/` contains small modifications to it and is distributed under the same MIT terms.


## License

MIT, see [LICENSE](LICENSE). This covers the code in this repository only, not the game or its assets.

