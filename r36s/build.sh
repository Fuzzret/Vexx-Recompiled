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

BUILD="$ROOT/vexx/build-r36s"
if [ "${VEXX_IN_DOCKER:-}" = "1" ]; then
    TOOLCHAIN="-DCMAKE_TOOLCHAIN_FILE=$ROOT/vexx/cmake/aarch64-linux-gnu.cmake"
else
    TOOLCHAIN=""
fi
# The generated code is several hundred thousand lines; -O1 builds it in a
# fraction of the time and memory of -O2. Raise with VEXX_GEN_OPT=-O2.
cmake -S "$ROOT/vexx" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DVEXX_GEN_OPT="${VEXX_GEN_OPT:--O1}" $TOOLCHAIN
cmake --build "$BUILD"

rm -rf "$OUT"
mkdir -p "$OUT/vexx/Vexx" "$OUT/vexx/conf"
cp "$ROOT/r36s/port/Vexx.sh" "$OUT/"
cp "$ROOT/r36s/port/vexx/README.md" "$OUT/vexx/"
cp "$ROOT/r36s/port/vexx/Vexx/PUT_GAME_FILES_HERE.txt" "$OUT/vexx/Vexx/"
cp "$BUILD/Vexx" "$OUT/vexx/vexx"
chmod +x "$OUT/Vexx.sh" "$OUT/vexx/vexx"
echo "PortMaster folder ready in $OUT (copy Vexx.sh and vexx/ into ports/)."
