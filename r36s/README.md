# Vexx on the R36S

`VexxR36SBuilder.exe` turns your own copy of Vexx into an R36S port. It runs on
a Windows PC and writes the finished game to the handheld's SD card. You do not
need to type any commands or install anything else.

This is early. One tester reports that it is playable on a real R36S, with long
streaks coming from the characters
([issue #19](https://github.com/Fuzzret/Vexx-Recompiled/issues/19)). If you try
it, please report how it goes (see
[If something goes wrong](#if-something-goes-wrong)).

## What you need

- A Windows 10 or 11 PC (64-bit) with 2 GB free.
- Your own Vexx Xbox disc image (`.iso`), North American or European. The
  builder tells you if yours is something else.
- An R36S, or a similar handheld, with firmware that has **PortMaster**
  (ArkOS and dArkOS do).
- The handheld's SD card, with 3 GB free, and a card reader.

## Steps

1. Download `VexxR36SBuilder.exe` from the
   [releases page](https://github.com/Fuzzret/Vexx-Recompiled/releases).
2. Turn the handheld off, take out the SD card with the games on it and put it
   in the PC. Windows may show several new drives, or offer to **format** one.
   **Do not format anything**: press Cancel. The drive you want is the one with
   a `ports` folder, often called `EASYROMS`.
3. Start `VexxR36SBuilder.exe`. The file is not signed, so Windows may warn
   you: choose **More info**, then **Run anyway**.
4. **Disc image:** press Browse and choose your `.iso`. If it is inside a `.zip`
   or `.7z`, unpack it first.
5. **The card's ports folder:** the builder usually finds it. If the box is
   empty, press Change and choose the `ports` folder on the card.
6. Press **Build**. It takes about three minutes on a fast PC and longer on a
   slow one, plus the time to copy 1.6 GB (European disc: 2.4 GB) to the card.
7. When it says Done, eject the card safely, put it back in the handheld and
   start **Vexx** from the Ports menu. If it is not listed, restart the
   handheld.

Hold **Select + Start** for a second to quit. The game saves what it has to
before it closes, so do not just switch the handheld off.

If your card has no `ports` folder that Windows can see, choose any folder on
the PC instead, then copy `Vexx.sh` and the `vexx` folder from it into the
handheld's `ports` folder yourself.

## Updating

Download the newer builder and run it the same way. Your saves and settings on
the card are kept.

## Settings

In the game, click **both sticks** together for the settings menu (picture
quality, resolution, aspect, volume, level select and more). Or edit `ports/vexx/conf/vexx_settings.ini` on the card with Notepad. The file
appears after the game has run once.

| Line | What it does |
|---|---|
| `quality=speed` | Lower resolution, faster. `balanced` is the default, `quality` is sharper |
| `aspect=4:3` | Or `16:9`, or `stretch` |
| `language=english` | Or `french`, `german`, `spanish`, `italian` (text and menus; cutscenes too with the European disc) |
| `swap_ab=1`, `swap_xy=1` | Swap A with B, or X with Y (also in the settings menu) |
| `swap_shoulders=1` | Swap L1 with L2 and R1 with R2 (also in the settings menu) |
| `remap=a=b,b=a` | Any other button layout |
| `vertex_upload=safe` | Try this if models are drawn with long streaks (also in the menu) |
| `run_ahead=0` | Try this next, if the streaks stay. Slower; read at the next start |
| `invert=right_y` | Flip a stick direction |

## If something goes wrong

- **The builder stops with an error:** the details are in
  `%TEMP%\VexxR36SBuilder.log` (paste that into the address bar of a File
  Explorer window).
- **The game does not start, crashes or is slow:** put the card back in the PC
  and get `ports/vexx/log.txt`.

Open an [issue](https://github.com/Fuzzret/Vexx-Recompiled/issues) with the
log, your handheld, its firmware and what you saw. Windows paths in the log may
include your user name, so check it before posting.

## For developers

`py -3 installer/build_installer.py --r36s` makes the builder (see
`installer/README.md`). On Linux, or with Docker, `r36s/build.sh` builds the
same port from a repository where the recompilation step has been run.
