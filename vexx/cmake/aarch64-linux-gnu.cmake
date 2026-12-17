# Cross-compile for 64-bit ARM Linux (R36S and other RK3326 handhelds).
# Used by r36s/build.sh inside the r36s/Dockerfile image, where the arm64
# SDL2, libepoxy, GLES and OpenSSL development packages are installed with
# Debian multiarch.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
set(CMAKE_C_COMPILER aarch64-linux-gnu-gcc)
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)
set(PKG_CONFIG_EXECUTABLE aarch64-linux-gnu-pkg-config CACHE FILEPATH "")
# Cortex-A35: tune for it, but stay on baseline ARMv8-A so the binary also
# runs on the other common handheld chips (A53/A55).
set(CMAKE_C_FLAGS_INIT "-mcpu=cortex-a35")
