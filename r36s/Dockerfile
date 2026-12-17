# Build image for the R36S (and other arm64 Linux handhelds).
#
# An x86-64 Debian 11 (bullseye) image with an aarch64 cross compiler and the
# arm64 development packages from Debian multiarch. Bullseye's glibc (2.31)
# is old enough for most handheld firmware; building on a newer distro would
# produce a binary that refuses to start on an older firmware.
FROM debian:bullseye

# Debian 11 reached the end of its support in 2026, and its packages are
# moving from deb.debian.org to archive.debian.org. The install tries the
# usual mirrors first and falls back to the archive if any download fails.
RUN set -e; \
    dpkg --add-architecture arm64; \
    pkgs="ca-certificates git python3 python3-pip cmake ninja-build pkg-config \
          gcc-aarch64-linux-gnu \
          libsdl2-dev:arm64 libepoxy-dev:arm64 libgles-dev:arm64 libegl-dev:arm64 \
          libssl-dev:arm64"; \
    if ! { apt-get update && apt-get install -y --no-install-recommends $pkgs; }; then \
      echo "Falling back to archive.debian.org"; \
      rm -rf /var/lib/apt/lists/*; \
      printf '%s\n' \
        'deb http://archive.debian.org/debian bullseye main' \
        'deb http://archive.debian.org/debian bullseye-updates main' \
        'deb http://archive.debian.org/debian-security bullseye-security main' \
        > /etc/apt/sources.list; \
      rm -f /etc/apt/sources.list.d/*.list /etc/apt/sources.list.d/*.sources; \
      echo 'Acquire::Check-Valid-Until "false";' > /etc/apt/apt.conf.d/99archive; \
      apt-get update; \
      apt-get install -y --no-install-recommends $pkgs; \
    fi; \
    rm -rf /var/lib/apt/lists/*

# Bullseye's CMake is 3.18; the project needs 3.20+.
RUN pip3 install --no-cache-dir "cmake>=3.20,<4"

# pkg-config looks only at the arm64 .pc files, so libepoxy and friends
# resolve to the target's copies.
ENV PKG_CONFIG_LIBDIR=/usr/lib/aarch64-linux-gnu/pkgconfig:/usr/share/pkgconfig

WORKDIR /src
