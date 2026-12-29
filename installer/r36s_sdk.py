"""The R36S cross compiler and the arm64 libraries it links against.

Used by build_installer.py --r36s. Both are downloaded once into
installer/cache/r36s/ and checked against the hashes below.

The compiler is Arm's GCC 10.3 for Windows: the guest registers live in host
registers on the handheld (recomp_host_regs.h), which clang cannot do. The
libraries are Debian 11's, as in r36s/Dockerfile: its glibc (2.31) is old
enough for most handheld firmware.
"""
import io
import os
import posixpath
import shutil
import tarfile

GCC = "gcc-arm-10.3-2021.07-mingw-w64-i686-aarch64-none-linux-gnu"
GCC_DOWNLOAD = (
    "https://developer.arm.com/-/media/Files/downloads/gnu-a/10.3-2021.07/binrel/" + GCC + ".tar.xz",
    "30cd231bf2dd224ae8b14e7ce147033093b7f9813dabb89bce8ab0ae79f586af")

DEBIAN = "http://archive.debian.org/debian/"
PACKAGES = [
    ("pool/main/g/glibc/libc6_2.31-13+deb11u11_arm64.deb",
     "baaa9aa184e2f21738c5819055e6740cc5b22f198e3f416e33f82b40ff6933d8"),
    ("pool/main/g/glibc/libc6-dev_2.31-13+deb11u11_arm64.deb",
     "28d478134722dcd4b0bd2045a199301d18713bf95947b9fce66634e7aeacab2e"),
    ("pool/main/l/linux/linux-libc-dev_5.10.223-1_arm64.deb",
     "8b6374a64412d33eac61d74f77b8f932da4b8a707ea8a614791e2a35b8917618"),
    ("pool/main/libs/libsdl2/libsdl2-2.0-0_2.0.14+dfsg2-3+deb11u1_arm64.deb",
     "8a8b0ef43a4d7825a23ea817e7dd656dde7fe3fe58e87d20c7fdfd4fc72f373c"),
    ("pool/main/libs/libsdl2/libsdl2-dev_2.0.14+dfsg2-3+deb11u1_arm64.deb",
     "77c694ed46f03290c61349261b03bf3765ec626454fcde22185326e939344845"),
    ("pool/main/libe/libepoxy/libepoxy0_1.5.5-1_arm64.deb",
     "cc66fbfd7b08de406873d792b07f17e19e70e37c8255fe33335b57d17379fdd5"),
    ("pool/main/libe/libepoxy/libepoxy-dev_1.5.5-1_arm64.deb",
     "bdff71a7d64cc61425632d18dad3252c32949d93f85a010e073e09ef4a2d50d5"),
    ("pool/main/libg/libglvnd/libegl-dev_1.3.2-1_arm64.deb",
     "e2ad8f861b423620dd202ee6dbd1f79ff09e427656d84b395cb19ff43cc77f2d"),
    ("pool/main/libg/libglvnd/libegl1_1.3.2-1_arm64.deb",
     "4b531a79399010d3377ce9b6094c8f5f3508bd18ea5b32008a6a1ec16e019a81"),
    ("pool/main/libg/libglvnd/libgles-dev_1.3.2-1_arm64.deb",
     "8fd9943bd37d02e0ef9e8983d880fe71aa171f2973c2c19d9fc5d9492bc13fe8"),
    ("pool/main/libg/libglvnd/libgles2_1.3.2-1_arm64.deb",
     "ae3fda1556b677519ff13d43295d7df678d3a9c39a21042e87d9255de1bc78b6"),
    ("pool/main/libg/libglvnd/libglvnd0_1.3.2-1_arm64.deb",
     "5d7a05a966d1df43ca440245dfc7e18a51fc974f665441fc87180a605a0481d9"),
    ("pool/main/libg/libglvnd/libgl-dev_1.3.2-1_arm64.deb",
     "cb40f975a9bf6916bb435378a1bdab4f2aec93ef4df91c7f2708900c84211e7d"),
    ("pool/main/o/openssl/libssl1.1_1.1.1w-0+deb11u1_arm64.deb",
     "fe7a7d313c87e46e62e614a07137e4a476a79fc9e5aab7b23e8235211280fee3"),
    ("pool/main/o/openssl/libssl-dev_1.1.1w-0+deb11u1_arm64.deb",
     "6223f761bd4b961aa0c7c1662a6e99ab31150a1a7e6529d440428b361a9c8c4a"),
]


def _ar_members(data):
    """The files in a Unix ar archive, which is what a .deb is."""
    assert data[:8] == b"!<arch>\n", "not a .deb"
    pos = 8
    while pos + 60 <= len(data):
        name = data[pos:pos + 16].decode().strip().rstrip("/")
        size = int(data[pos + 48:pos + 58])
        yield name, data[pos + 60:pos + 60 + size]
        pos += 60 + size + (size & 1)


def make_sysroot(debs, dest):
    """Unpack .deb files into dest. Windows has no symlinks to speak of, so
    each link becomes a copy of what it points at."""
    links = {}
    for deb in debs:
        with open(deb, "rb") as fh:
            data = dict(_ar_members(fh.read()))
        name = next(n for n in data if n.startswith("data.tar"))
        with tarfile.open(fileobj=io.BytesIO(data[name])) as t:
            for m in t:
                path = posixpath.normpath(m.name)
                if path.startswith(("..", "/")) or ":" in path:
                    continue
                # Of the documentation, only the copyright files are wanted.
                if path.startswith("usr/share/") and not path.endswith("/copyright"):
                    continue
                if m.issym():
                    to = m.linkname
                    to = to.lstrip("/") if to.startswith("/") else posixpath.join(posixpath.dirname(path), to)
                    links[path] = posixpath.normpath(to)
                elif m.isfile():
                    out = os.path.join(dest, path)
                    os.makedirs(os.path.dirname(out), exist_ok=True)
                    with open(out, "wb") as fh:
                        shutil.copyfileobj(t.extractfile(m), fh)
    for path, to in links.items():
        seen = set()
        while to in links and to not in seen:
            seen.add(to)
            to = links[to]
        src = os.path.join(dest, to)
        if os.path.isfile(src):
            os.makedirs(os.path.dirname(os.path.join(dest, path)), exist_ok=True)
            shutil.copyfile(src, os.path.join(dest, path))
    cm = os.path.join(dest, "usr", "lib", "aarch64-linux-gnu", "cmake", "SDL2")
    for f in os.listdir(cm):
        os.remove(os.path.join(cm, f))
    with open(os.path.join(cm, "sdl2-config.cmake"), "w", newline="\n") as fh:
        fh.write(SDL2_CONFIG)


# Debian's own CMake files for SDL2 name /usr/include, which on the PC that
# builds is not where it is. This one is relative to itself.
SDL2_CONFIG = """get_filename_component(_usr "${CMAKE_CURRENT_LIST_DIR}/../../../.." ABSOLUTE)
set(SDL2_INCLUDE_DIRS "${_usr}/include/SDL2;${_usr}/include/aarch64-linux-gnu")
set(SDL2_LIBRARIES SDL2::SDL2)
if(NOT TARGET SDL2::SDL2)
    add_library(SDL2::SDL2 SHARED IMPORTED)
    set_target_properties(SDL2::SDL2 PROPERTIES
        IMPORTED_LOCATION "${_usr}/lib/aarch64-linux-gnu/libSDL2-2.0.so"
        IMPORTED_SONAME "libSDL2-2.0.so.0"
        INTERFACE_INCLUDE_DIRECTORIES "${SDL2_INCLUDE_DIRS}"
        INTERFACE_COMPILE_DEFINITIONS "_REENTRANT")
endif()
"""


def unpack_gcc(archive, dest_parent):
    """The whole compiler, once. Returns its folder."""
    root = os.path.join(dest_parent, GCC)
    if not os.path.exists(os.path.join(root, "ok")):
        shutil.rmtree(root, ignore_errors=True)
        with tarfile.open(archive) as t:
            t.extractall(dest_parent, filter="tar")
        # A patched copy of the pthread.h of Arm's own, newer C library. It
        # would be found before Debian's and does not fit it.
        os.remove(os.path.join(root, "lib", "gcc", "aarch64-none-linux-gnu", "10.3.1",
                               "include-fixed", "pthread.h"))
        open(os.path.join(root, "ok"), "w").close()
    return root
