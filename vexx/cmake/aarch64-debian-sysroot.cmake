# Cross-compile for the R36S with Arm's GCC against an unpacked Debian 11
# arm64 root (installer/r36s_sdk.py), as installer/build_installer.py --r36s
# does on Windows. The Docker build uses aarch64-linux-gnu.cmake instead.
#
#   -DVEXX_GCC=<compiler folder> -DVEXX_SYSROOT=<sysroot>
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES VEXX_GCC VEXX_SYSROOT)

set(CMAKE_C_COMPILER "${VEXX_GCC}/bin/aarch64-none-linux-gnu-gcc.exe")
set(CMAKE_SYSROOT "${VEXX_SYSROOT}")
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)

# Arm's compiler does not know Debian's per-architecture folders.
set(_lib "${VEXX_SYSROOT}/usr/lib/aarch64-linux-gnu")
set(CMAKE_C_FLAGS_INIT
    "-mcpu=cortex-a35 -fPIE -isystem \"${VEXX_SYSROOT}/usr/include/aarch64-linux-gnu\" -B\"${_lib}/\"")
set(CMAKE_EXE_LINKER_FLAGS_INIT
    "-pie -L\"${_lib}\" -L\"${VEXX_SYSROOT}/lib/aarch64-linux-gnu\" -Wl,-rpath-link,\"${_lib}\" -Wl,-rpath-link,\"${VEXX_SYSROOT}/lib/aarch64-linux-gnu\" -Wl,--allow-shlib-undefined")

set(CMAKE_FIND_ROOT_PATH "${VEXX_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
