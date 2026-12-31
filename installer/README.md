# VexxSetup.exe

(For Linux and the Steam Deck, see [linux/README.md](linux/README.md).)

A Windows installer for which the player needs only their own Vexx disc image
(`.iso`). It contains no game files and no code made from the game: it carries
the tools, and builds the game on the player's PC.

## For players

Run `VexxSetup.exe`, choose the `.iso`, press Install. It takes about three
minutes on a fast PC and longer on a slow one, needs 3 GB free while it works
(1.7 GB afterwards) and no administrator rights. Windows 10 (1903) or 11, 64-bit.

- Windows may warn about an unknown publisher, because the file is not signed.
- Only the release whose `default.xbe` is listed in `recompile.py` is accepted.
  The port relies on addresses in that program.
- Installing again over an old version updates it and keeps the settings.
- Remove it from Windows' list of installed apps. Saved games are kept, in
  `%LOCALAPPDATA%\xboxrecomp`.
- If it fails, the details are in `%TEMP%\VexxSetup.log`.

Unattended: `VexxSetup.exe /silent "/iso=D:\vexx.iso" "/dir=D:\Games\Vexx" [/noshortcuts]`
(exit code 0 when it worked).

## Building it

    py -3 installer/build_installer.py

Needs git, CMake, Ninja, Python 3.12 or later and a clone of XboxRecomp in
`xboxrecomp/` (script 01). The result is `installer/dist/VexxSetup.exe`. The
first run downloads LLVM-MinGW, Python and capstone, and checks their hashes.
Rebuild it after changing anything in `vexx/src`, `tools/optimize_gen.py` or
`patches/`: the toolkit comes from the pinned commit plus the patch, so edits
in `xboxrecomp/` count only once the patch is regenerated.

## VexxR36SBuilder.exe

    py -3 installer/build_installer.py --r36s

The same program for the R36S: it builds the handheld's game from the player's
disc on their PC and writes it to the SD card's `ports` folder. Player
instructions are in [r36s/README.md](../r36s/README.md). Unattended:
`VexxR36SBuilder.exe /silent "/iso=D:\vexx.iso" "/dir=E:\ports"`.

It differs from the Windows setup in what it carries: Arm's GCC 10.3 for
Windows instead of clang (only GCC can keep the guest's registers in the
processor's, which matters on this chip), the Debian 11 arm64 headers and
libraries to build against (`r36s_sdk.py`), and the launcher from `r36s/port/`.
The program needs SDL2, OpenGL ES and glibc 2.29 or newer on the handheld.

## How it works

| File | Purpose |
|---|---|
| `VexxSetup.cs` | The window, unpacking, shortcuts, uninstaller |
| `recompile.py` | ISO -> game files -> C -> `Vexx.exe`, on the player's PC |
| `build_installer.py` | Puts the payload together |
| `VexxR36S.cs` | The R36S builder's window |
| `r36s_sdk.py` | Downloads and unpacks the R36S compiler and libraries |
| `vexx_seeds.json` | Function entries the disassembler misses, found by hand (script 02 uses it too) |

The toolkit's runtime and `vexx/src` are compiled in advance with clang; the
player's PC translates the game's own code, compiles that, and links the two.

The translator is XboxRecomp **v0.16.0**, not the v0.19.0 the runtime comes
from. The known-good `vexx/src/recomp/gen` was made with it, and v0.19's output
differs in every file and is untested. `patches/xboxrecomp-translator-v0.16.patch`
holds our one fix to it and two upstream speed-ups of the disassembler (33
minutes to 72 seconds). Its output was compared with `gen_opt`: the same code,
except for comments and the declarations of the six overridden functions.
