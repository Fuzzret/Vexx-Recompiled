#!/bin/sh
# Build Vexx for the R36S and lay out a PortMaster folder in r36s/dist/.
#
#   r36s/build.sh            build in the Docker image (any x86-64 Linux/WSL host)
#   r36s/build.sh --native   build with this machine's own compiler (arm64 Linux)
#
# Needs the generated code first: run "02 disassembly and recompilation.ps1"
# (or the same Python steps by hand) so vexx/src/recomp/gen/ exists.
# Game files are never copied: put your own disc's files in
# ports/vexx/Vexx/ on the device.
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/r36s/dist"

if [ ! -d "$ROOT/vexx/src/recomp/gen" ]; then
    echo "vexx/src/recomp/gen is missing: run the recompilation step first." >&2
    exit 1
fi
if [ ! -d "$ROOT/xboxrecomp" ]; then
    echo "xboxrecomp/ is missing: clone it next to vexx/ (see README)." >&2
    exit 1
fi

if [ "${1:-}" != "--native" ] && [ "${VEXX_IN_DOCKER:-}" != "1" ]; then
    docker build -t vexx-r36s-build "$ROOT/r36s"
    exec docker run --rm -e VEXX_IN_DOCKER=1 -u "$(id -u):$(id -g)" \
        -v "$ROOT:/src" vexx-r36s-build sh /src/r36s/build.sh
fi

# The faster form of the generated code (vexx/src/recomp/gen_opt), which the
# build uses when it is there.
python3 "$ROOT/tools/optimize_gen.py" > /dev/null

BUILD="$ROOT/vexx/build-r36s"
if [ "${VEXX_IN_DOCKER:-}" = "1" ]; then
    TOOLCHAIN="-DCMAKE_TOOLCHAIN_FILE=$ROOT/vexx/cmake/aarch64-linux-gnu.cmake"
else
    TOOLCHAIN=""
fi
# -O2 matters on this CPU. VEXX_GEN_OPT=-O1 for a build machine short of memory.
cmake -S "$ROOT/vexx" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DVEXX_GEN_OPT="${VEXX_GEN_OPT:--O2}" $TOOLCHAIN
cmake --build "$BUILD"

rm -rf "$OUT"
mkdir -p "$OUT/vexx/Vexx" "$OUT/vexx/conf" "$OUT/vexx/saves"
cp "$ROOT/r36s/port/Vexx.sh" "$OUT/"
cp "$ROOT/r36s/port/vexx/README.md" "$ROOT/r36s/port/vexx/BUILD_THE_PROGRAM.txt" "$OUT/vexx/"
cp "$ROOT/r36s/port/vexx/Vexx/PUT_GAME_FILES_HERE.txt" "$OUT/vexx/Vexx/"
# Not "vexx": beside the Vexx/ folder that is the same name on the card's
# file system, which ignores case.
cp "$BUILD/Vexx" "$OUT/vexx/vexx.aarch64"
chmod +x "$OUT/Vexx.sh" "$OUT/vexx/vexx.aarch64"

# Libraries that not every handheld firmware ships go in libs.aarch64/,
# which Vexx.sh puts on LD_LIBRARY_PATH. Only the ones the binary asks for
# are copied.
if [ "${VEXX_IN_DOCKER:-}" = "1" ]; then
    READELF=aarch64-linux-gnu-readelf
    OBJDUMP=aarch64-linux-gnu-objdump
    LIBDIR=/usr/lib/aarch64-linux-gnu
else
    READELF=readelf
    OBJDUMP=objdump
    LIBDIR=$(dirname "$(ldconfig -p | awk '/libc.so.6/ {print $NF; exit}')")
fi
NEEDED=$($READELF -d "$OUT/vexx/vexx" | sed -n 's/.*Shared library: \[\(.*\)\]/\1/p')
for lib in libepoxy.so.0 libcrypto.so.1.1; do
    if echo "$NEEDED" | grep -qx "$lib" && [ -e "$LIBDIR/$lib" ]; then
        mkdir -p "$OUT/vexx/libs.aarch64"
        cp -L "$LIBDIR/$lib" "$OUT/vexx/libs.aarch64/"
    fi
done

# What the firmware has to provide, so a "will it start" question can be
# answered before copying anything to the device.
echo "Shared libraries the binary needs:"
echo "$NEEDED" | sed 's/^/  /'
echo "Newest glibc version it needs: $($OBJDUMP -T "$OUT/vexx/vexx.aarch64" | grep -o 'GLIBC_[0-9.]*' | sort -uV | tail -n 1)"
echo "PortMaster folder ready in $OUT (copy Vexx.sh and vexx/ into ports/)."
