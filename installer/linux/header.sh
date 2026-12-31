#!/bin/sh
# Vexx - Recompiled @VERSION@: installer for x86-64 Linux PCs.
#
#   sh VexxSetup-Linux.run                     asks for your disc image
#   sh VexxSetup-Linux.run /path/to/vexx.iso
#   sh VexxSetup-Linux.run --help              all options
#
# It holds no game files and nothing made from the game: it builds the game on
# this PC from your own disc image. No root needed.
# Everything after the last line of this script is a tar.xz archive.
set -eu

say() {
    echo "$1" >&2
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ] && [ ! -t 2 ]; then
        zenity --error --no-markup --text="$1" 2>/dev/null || kdialog --error "$1" 2>/dev/null || true
    fi
}

[ "$(uname -m)" = x86_64 ] || { say "This installer is for x86-64 PCs; this is $(uname -m)."; exit 1; }
command -v xz >/dev/null 2>&1 || { say "The 'xz' program is missing. Install it (package xz or xz-utils) and try again."; exit 1; }

cache=${XDG_CACHE_HOME:-$HOME/.cache}
mkdir -p "$cache"
work=$(mktemp -d "$cache/vexx-setup.XXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 130' INT TERM HUP

echo "Unpacking the installer..."
# tar says the same thing for each of thousands of files: one message instead.
if ! tail -n +@SKIP@ "$0" | tar -xJf - -C "$work" 2>/dev/null; then
    say "The installer could not be unpacked into $cache. The download may be incomplete, or there is less than 1 GB free there."
    exit 1
fi
"$work/python/bin/python3" -I "$work/setup.py" "$@"
exit $?
