# Vexx - Recompiled (PortMaster)

1. Copy `Vexx.sh` and this `vexx/` folder into your `ports/` folder.
2. If this folder has no `vexx` program yet, build it from your own disc:
   `BUILD_THE_PROGRAM.txt` has the steps.
3. Copy the files from your own Vexx disc into `ports/vexx/Vexx/`
   (`default.xbe` and the data files beside it).
4. Start **Vexx** from the Ports menu. Hold Select+Start for a second to
   quit; the game writes its saves to the card first.

Settings live in `ports/vexx/conf/vexx_settings.ini` (written on first run):

- `[graphics] quality`: `speed` (half resolution, fastest), `balanced`
  (the default) or `quality` (sharper, slower).
- `[graphics]` resolution scale, texture filtering, vsync and frame cap.
- `[display] aspect`: `4:3`, `16:9` or `stretch`.
- `[controls] remap`: pairs such as `a=b,b=a` to swap buttons. Names: a b x y
  black white left_trigger right_trigger start back left_thumb right_thumb
  dpad_up dpad_down dpad_left dpad_right.
- `[controls] invert`: any of `left_x left_y right_x right_y`.

Saves are in `ports/vexx/saves/`. The Xbox hard disk images, which are
large but mostly empty, stay in `~/.local/share/vexx-recompiled/` on the
system partition, because the card's ports partition cannot hold them
sparsely.

The log of the last run is `ports/vexx/log.txt`. If something goes wrong,
`docs/first-runs.md` in the repository says what the log lines mean.
