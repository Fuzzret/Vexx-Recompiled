# Build image for the R36S (and other arm64 Linux handhelds).
#
# An x86-64 Debian 11 (bullseye) image with an aarch64 cross compiler and the
# arm64 development packages from Debian multiarch. Bullseye's glibc (2.31)
# is old enough for most handheld firmware; building on a newer distro would
# produce a binary that refuses to start on an older firmware.
FROM debian:bullseye

RUN dpkg --add-architecture arm64 \
 && apt-get update \
 && apt-get install -y --no-install-recommends \
      ca-certificates git python3 python3-pip cmake ninja-build pkg-config \
      gcc-aarch64-linux-gnu \
      libsdl2-dev:arm64 libepoxy-dev:arm64 libgles-dev:arm64 libegl-dev:arm64 \
      libssl-dev:arm64 \
 && rm -rf /var/lib/apt/lists/*

# Bullseye's CMake is 3.18; the project needs 3.20+.
RUN pip3 install --no-cache-dir "cmake>=3.20,<4"

# pkg-config looks only at the arm64 .pc files, so libepoxy and friends
# resolve to the target's copies.
ENV PKG_CONFIG_LIBDIR=/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig

WORKDIR /src
