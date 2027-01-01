#!/usr/bin/env python3
"""Build VexxSetup-Linux.run, the installer for x86-64 Linux PCs.

    python3 installer/build_linux.py --version v0.1.0-beta.8

Runs on x86-64 Linux (WSL will do) and needs git, CMake, Ninja, xz and a clone
of XboxRecomp in xboxrecomp/. Everything else is downloaded once into
installer/cache/linux/ and checked against the hashes below.

What goes in: a compiler (Zig, which builds for an old glibc on any host), a
Python with capstone for the translator, the translator, and the runtime
already compiled. The player's PC compiles only the code made from their disc,
so it needs no development packages and no root. No game files and no code made
from the game are in the result.

The work is done in installer/build-linux/, or in $VEXX_BUILD (on WSL, a folder
on the Linux disk is many times faster than one under /mnt).
"""
import io
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tarfile
import zipfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import build_installer as common
import r36s_sdk
import retarget
from build_installer import HERE, ROOT, copy, run

CACHE = os.path.join(HERE, "cache", "linux")
BUILD = os.environ.get("VEXX_BUILD") or os.path.join(HERE, "build-linux")
DIST = os.path.join(HERE, "dist")
NAME = "VexxSetup-Linux.run"

# glibc the programs ask for at most: 2.28 is Debian 10, Ubuntu 18.10, RHEL 8.
TARGET = "x86_64-linux-gnu.2.28"

ZIG = "zig-x86_64-linux-0.15.2"
DOWNLOADS = {
    ZIG + ".tar.xz": (
        "https://ziglang.org/download/0.15.2/" + ZIG + ".tar.xz",
        "02aa270f183da276e5b5920b1dac44a63f1a49e55050ebde3aecc9eb82f93239"),
    "python.tar.gz": (
        "https://github.com/astral-sh/python-build-standalone/releases/download/20261215/"
        "cpython-3.12.16%2B20261215-x86_64-unknown-linux-gnu-install_only_stripped.tar.gz",
        "482ab7e324d42b0701f9ae88a8a86e9591b84a9a89d69e91d760796474609aad"),
    "capstone-linux.whl": (
        "https://files.pythonhosted.org/packages/15/3e/3a4f45dd4eda6fc8051f76bf3ed50ead6040d827000371211fbaaf057625/"
        "capstone-5.0.7-py3-none-manylinux_2_17_x86_64.manylinux2014_x86_64.whl",
        "b809a9654844ce0d35099121a851ddd2ab2689df1ff6687037babcedcaae6391"),
}
# Headers only, from Debian 11, to compile the runtime against.
PACKAGES = [
    ("pool/main/libs/libsdl2/libsdl2-dev_2.0.14+dfsg2-3+deb11u1_amd64.deb",
     "509625ecf274d1d9c8209c48c297755d7baf199f5f8d42559035a7c185224908"),
    ("pool/main/libg/libglvnd/libgles-dev_1.3.2-1_amd64.deb",
     "969e9197d8b8a36780f9b5d86f7c3066cdfef9dd7cdc3aee59a1870415c53578"),
    ("pool/main/libg/libglvnd/libegl-dev_1.3.2-1_amd64.deb",
     "2847662b23487d5b1e467bca8cc8753baa880f794744a9b492c978bd5514b286"),
    ("pool/main/libg/libglvnd/libgl-dev_1.3.2-1_amd64.deb",        # KHR/khrplatform.h
     "a6487873f2706bbabf9346cdb190f47f23a1464f31cecf92c363bac37c342f2f"),
    ("pool/main/o/openssl/libssl-dev_1.1.1w-0+deb11u1_amd64.deb",
     "56aab36e214954ff19e55cb7ebc96921ebd6387c266c906649ad909933d455b7"),
]
HEADER_DIRS = ("SDL2", "GLES2", "GLES3", "KHR", "EGL", "openssl")
# Only these: the player's PC has them. The program is linked against empty
# stand-ins with their names, so nothing here depends on this PC's versions.
STUBS = {"SDL2": ("libSDL2-2.0.so.0", "SDL_"), "GLESv2": ("libGLESv2.so.2", "gl[A-Z]")}


def fetch(name):
    url, want = DOWNLOADS[name]
    return common.fetch(os.path.join("linux", name), url, want)


def headers(dest):
    """inc/SDL2, inc/GLES3 ... from the Debian packages, and nothing else of
    /usr/include: the C library's headers are the compiler's own."""
    for path, want in PACKAGES:
        deb = common.fetch(os.path.join("linux", posixpath.basename(path)), r36s_sdk.DEBIAN + path, want)
        with open(deb, "rb") as fh:
            members = dict(r36s_sdk._ar_members(fh.read()))
        data = next(n for n in members if n.startswith("data.tar"))
        with tarfile.open(fileobj=io.BytesIO(members[data])) as t:
            for m in t:
                parts = posixpath.normpath(m.name).split("/")
                if not m.isfile() or parts[:2] != ["usr", "include"] or ".." in parts:
                    continue
                rest = parts[2:]
                if rest[0] == "x86_64-linux-gnu":
                    rest = rest[1:]
                if rest[0] in HEADER_DIRS:
                    out = os.path.join(dest, *rest)
                    os.makedirs(os.path.dirname(out), exist_ok=True)
                    with open(out, "wb") as fh:
                        shutil.copyfileobj(t.extractfile(m), fh)


def toolchain():
    """Unpacked into the build folder each time: it has thousands of files, and
    on the Linux disk that takes seconds."""
    print("compiler", flush=True)
    archive = fetch(ZIG + ".tar.xz")
    with tarfile.open(archive) as t:
        t.extractall(BUILD, filter="tar")
    return os.path.join(BUILD, ZIG)


def script(path, text):
    with open(path, "w", newline="\n") as fh:
        fh.write("#!/bin/sh\n" + text + "\n")
    os.chmod(path, 0o755)
    return path


def empty_library(zig, path, soname, symbols):
    c = path + ".c"
    with open(c, "w") as fh:
        fh.write("".join("void %s(void) {}\n" % s for s in symbols) or "int nothing;\n")
    run([os.path.join(zig, "zig"), "cc", "-target", TARGET, "-shared", "-fPIC", "-nostdlib",
         "-fno-builtin", "-Wl,-soname," + soname, c, "-o", path])


def runtime(pay, proj, zig, sysroot):
    """The toolkit's libraries and our own sources, compiled."""
    print("runtime")
    tools = os.path.join(BUILD, "bin")
    os.makedirs(tools)
    z = '"%s"' % os.path.join(zig, "zig")
    cc = script(os.path.join(tools, "cc"), 'exec %s cc -target %s -fno-sanitize=undefined "$@"' % (z, TARGET))
    ar = script(os.path.join(tools, "ar"), 'exec %s ar "$@"' % z)
    ranlib = script(os.path.join(tools, "ranlib"), 'exec %s ranlib "$@"' % z)

    inc = os.path.join(sysroot, "include")
    lib = os.path.join(sysroot, "lib")
    os.makedirs(lib)
    headers(inc)
    # CMake only wants them to exist: nothing is linked in this build.
    for name in ("SDL2", "GLESv2", "crypto"):
        empty_library(zig, os.path.join(lib, "lib%s.so" % name), "lib%s.so" % name, [])
    cm = os.path.join(sysroot, "cmake")
    os.makedirs(cm)
    with open(os.path.join(cm, "SDL2Config.cmake"), "w") as fh:
        fh.write("""set(SDL2_FOUND TRUE)
set(SDL2_INCLUDE_DIRS "%(inc)s/SDL2")
set(SDL2_LIBRARIES SDL2::SDL2)
if(NOT TARGET SDL2::SDL2)
    add_library(SDL2::SDL2 SHARED IMPORTED)
    set_target_properties(SDL2::SDL2 PROPERTIES IMPORTED_LOCATION "%(lib)s/libSDL2.so"
        INTERFACE_INCLUDE_DIRECTORIES "%(inc)s;%(inc)s/SDL2" INTERFACE_COMPILE_DEFINITIONS _REENTRANT)
endif()
""" % {"inc": inc, "lib": lib})

    obj = os.path.join(BUILD, "obj")
    libs = [l for l in common.RUNTIME_LIBS if l != "xbox_d3d8"] + ["platform"]
    run(["cmake", "-S", proj, "-B", obj, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_C_COMPILER=" + cc, "-DCMAKE_AR=" + ar, "-DCMAKE_RANLIB=" + ranlib,
         "-DSDL2_DIR=" + cm, "-DVEXX_GLES_LIB=" + os.path.join(lib, "libGLESv2.so"),
         "-DOPENSSL_INCLUDE_DIR=" + inc, "-DOPENSSL_CRYPTO_LIBRARY=" + os.path.join(lib, "libcrypto.so"),
         "-DCMAKE_C_FLAGS=-isystem %s" % inc])
    run(["cmake", "--build", obj, "--target", "vexx_glue"] + libs)
    found = {}
    for d, _, files in os.walk(obj):
        for f in files:
            if f.endswith(".a") or (f.endswith(".o") and "vexx_glue.dir" in d):
                found[f] = os.path.join(d, f)
    mains = ["main_posix.c.o", "recomp_manual.c.o"]
    for f in ["lib%s.a" % l for l in libs] + mains + ["nv2a_gles_backend.c.o"]:
        copy(found[f], os.path.join(pay, "runtime", f))
    # The files with addresses in them, once more for each other release.
    for r in common.RELEASES:
        table = os.path.join(HERE, "releases", r + ".json")
        for f in mains:
            src = f.rsplit(".", 1)[0]
            retarget.convert(table, os.path.join(ROOT, "vexx", "src", src), os.path.join(proj, "src", src))
        run(["cmake", "--build", obj, "--target", "vexx_glue"])
        for d, _, files in os.walk(obj):
            for f in files:
                if f in mains and "vexx_glue.dir" in d:
                    copy(os.path.join(d, f), os.path.join(pay, r, "runtime", f))


def stubs(pay, zig):
    """Stand-ins for SDL2 and GLESv2 with exactly the functions the runtime calls."""
    print("library stand-ins")
    wanted = set()
    for d, _, files in os.walk(pay):
        for f in files:
            if f.endswith((".o", ".a")):
                out = subprocess.run(["nm", "-u", "--format=posix", os.path.join(d, f)],
                                     stdout=subprocess.PIPE, check=True).stdout.decode()
                wanted.update(l.split()[0] for l in out.splitlines() if " " in l)
    for short, (soname, pattern) in STUBS.items():
        symbols = sorted(s for s in wanted if re.match(pattern, s))
        if not symbols:
            sys.exit("the runtime calls nothing of " + short)
        path = os.path.join(pay, "stubs", "lib%s.so" % short)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        empty_library(zig, path, soname, symbols)
        os.remove(path + ".c")
        print("  %s: %d functions" % (soname, len(symbols)))


def trimmed_zig(pay, zig):
    """Zig builds for dozens of systems; keep what one of them needs."""
    dest = os.path.join(pay, "toolchain")
    copy(os.path.join(zig, "zig"), os.path.join(dest, "zig"))
    os.chmod(os.path.join(dest, "zig"), 0o755)
    copy(os.path.join(zig, "LICENSE"), os.path.join(pay, "licenses", "Zig.txt"))
    keep_headers = {"generic-glibc", "x86_64-linux-gnu", "x86-linux-gnu", "x86-linux-any", "any-linux-any"}
    keep_libc = {"glibc", "include"}

    def skip(folder, names):
        rel = os.path.relpath(folder, os.path.join(zig, "lib")).replace(os.sep, "/")
        if rel == ".":
            return [n for n in names if n in ("docs", "libcxx", "libcxxabi", "libtsan", "libunwind", "libfuzzer")]
        if rel == "libc":
            return [n for n in names if os.path.isdir(os.path.join(folder, n)) and n not in keep_libc]
        if rel == "libc/include":
            return [n for n in names if n not in keep_headers]
        return []
    shutil.copytree(os.path.join(zig, "lib"), os.path.join(dest, "lib"), ignore=skip)


def main():
    args = sys.argv[1:]
    if len(args) != 2 or args[0] != "--version" or not re.match(r"v\d+\.\d+\.\d+(-[a-z]+\.\d+)?$", args[1]):
        sys.exit("usage: build_linux.py --version vX.Y.Z[-beta.N]")
    version = args[1]
    if not sys.platform.startswith("linux") or os.uname().machine != "x86_64":
        sys.exit("run this on x86-64 Linux (WSL will do)")
    shutil.rmtree(BUILD, ignore_errors=True)
    pay = os.path.join(BUILD, "payload")
    os.makedirs(pay)
    os.makedirs(CACHE, exist_ok=True)
    py_tar, cap_whl = fetch("python.tar.gz"), fetch("capstone-linux.whl")
    zig = toolchain()

    print("translator")
    tr = os.path.join(BUILD, "translator")
    common.checkout(common.TRANSLATOR_COMMIT, common.TRANSLATOR_PATCH, tr, ["tools", "templates"])
    for d, _, files in os.walk(os.path.join(tr, "tools")):
        for f in files:
            rel = os.path.relpath(os.path.join(d, f), tr)
            if not f.startswith("test_") and f.endswith((".py", ".json")):
                copy(os.path.join(tr, rel), os.path.join(pay, "translator", rel))
    types = os.path.join("templates", "runtime", "recomp_types.h")
    copy(os.path.join(tr, types), os.path.join(pay, "translator", types))

    rt = os.path.join(BUILD, "xboxrecomp")
    common.checkout(common.RUNTIME_COMMIT, common.RUNTIME_PATCH, rt,
                    ["src", "include", "cmake", "tests", "CMakeLists.txt", "LICENSE", "LICENSES", "NOTICE"])
    # vexx/ without the generated code, so that none can get in.
    proj = os.path.join(BUILD, "vexx")
    shutil.copytree(os.path.join(ROOT, "vexx", "src"), os.path.join(proj, "src"),
                    ignore=lambda d, names: [n for n in names if n.startswith("gen") or n.endswith(".orig")])
    copy(os.path.join(ROOT, "vexx", "CMakeLists.txt"), os.path.join(proj, "CMakeLists.txt"))
    runtime(pay, proj, zig, os.path.join(BUILD, "sysroot"))
    stubs(pay, zig)
    print("trimmed compiler")
    trimmed_zig(pay, zig)

    print("python")
    with tarfile.open(py_tar) as t:
        # Without the parts an installer has no use for: Tk, the headers, pip.
        unwanted = re.compile(r"python/(include|share|lib/(tcl|tk|itcl|thread|Tix|pkgconfig)|"
                              r"lib/python3\.\d+/(test|idlelib|tkinter|ensurepip|lib2to3|turtledemo|"
                              r"site-packages/pip|config-))|.*(/__pycache__/|libtcl|libtk|_tkinter)")
        t.extractall(pay, members=(m for m in t if not unwanted.match(m.name)), filter="tar")
    with zipfile.ZipFile(cap_whl) as z:
        for i in z.namelist():
            if i.startswith("capstone/") and "/include/" not in i and not i.endswith(".a"):
                z.extract(i, os.path.join(pay, "translator"))

    print("licences")
    lic = os.path.join(pay, "licenses")
    copy(os.path.join(ROOT, "LICENSE"), os.path.join(lic, "Vexx-Recompiled.txt"))
    copy(os.path.join(rt, "LICENSE"), os.path.join(lic, "XboxRecomp.txt"))
    copy(os.path.join(rt, "NOTICE"), os.path.join(lic, "XboxRecomp-NOTICE.txt"))
    copy(os.path.join(rt, "LICENSES", "LGPL-2.1.txt"), os.path.join(lic, "LGPL-2.1.txt"))
    copy(os.path.join(ROOT, "patches", common.RUNTIME_PATCH), os.path.join(lic, common.RUNTIME_PATCH))
    pylib = next(d for d in os.listdir(os.path.join(pay, "python", "lib")) if d.startswith("python3"))
    copy(os.path.join(pay, "python", "lib", pylib, "LICENSE.txt"), os.path.join(lic, "Python.txt"))
    with zipfile.ZipFile(cap_whl) as z:
        for i in z.namelist():
            if ".dist-info/" in i and "LICENSE" in i.upper() and not i.endswith("/"):
                with open(os.path.join(lic, "capstone-" + os.path.basename(i)), "wb") as fh:
                    fh.write(z.read(i))
    with open(os.path.join(lic, "SOURCE.txt"), "w") as fh:
        fh.write("The game program contains the XboxRecomp runtime, parts of which come from xemu and are\n"
                 "under the LGPL 2.1 (see XboxRecomp-NOTICE.txt). Its source:\n"
                 "    https://github.com/sp00nznet/xboxrecomp at commit\n    " + common.RUNTIME_COMMIT + "\n"
                 "with " + common.RUNTIME_PATCH + " (in this folder) applied.\n")

    for f in ("recompile.py", "vexx_seeds.json"):
        copy(os.path.join(HERE, f), os.path.join(pay, f))
    for f in ("setup.py", "updater.py"):
        copy(os.path.join(HERE, "linux", f), os.path.join(pay, f))
    copy(os.path.join(ROOT, "tools", "optimize_gen.py"), os.path.join(pay, "optimize_gen.py"))
    copy(os.path.join(ROOT, "vexx", "src", "recomp_manual.c"), os.path.join(pay, "recomp_manual.c"))
    for r in common.RELEASES:
        table = os.path.join(HERE, "releases", r + ".json")
        copy(table, os.path.join(pay, "releases", r + ".json"))
        for src in (("installer", "vexx_seeds.json"), ("tools", "optimize_gen.py"),
                    ("vexx", "src", "recomp_manual.c")):
            retarget.convert(table, os.path.join(ROOT, *src), os.path.join(pay, r, src[-1]))
    with open(os.path.join(pay, "VERSION"), "w") as fh:
        fh.write(version + "\n")

    print("installer")
    bad = []
    for d, _, fs in os.walk(pay):
        bad += [f for f in fs if f.lower().endswith((".xbe", ".tre", ".xmv", ".iso", ".xbx"))
                or f.startswith(("recomp_0", "recomp_dispatch", "recomp_funcs"))]
    if bad:
        sys.exit("game files or generated code in the payload: %s" % bad)
    tar = os.path.join(BUILD, "payload.tar.xz")
    env = dict(os.environ, XZ_OPT="-9 -T0")
    run(["tar", "-cJf", tar, "--owner=0", "--group=0", "-C", pay, "."], env=env)
    with open(os.path.join(HERE, "linux", "header.sh"), "rb") as fh:
        head = fh.read().replace(b"\r\n", b"\n").replace(b"@VERSION@", version.encode())
    head = head.replace(b"@SKIP@", str(head.count(b"\n") + 1).encode())
    unpacked = sum(os.path.getsize(os.path.join(d, f)) for d, _, fs in os.walk(pay)
                   for f in fs if not os.path.islink(os.path.join(d, f)))
    os.makedirs(DIST, exist_ok=True)
    out = os.path.join(DIST, NAME)
    with open(out, "wb") as fh:
        fh.write(head)
        with open(tar, "rb") as t:
            shutil.copyfileobj(t, fh, 1 << 20)
    os.chmod(out, 0o755)
    print("%s %s: %.1f MB (%.0f MB unpacked)" % (out, version, os.path.getsize(out) / 1e6, unpacked / 1e6))


if __name__ == "__main__":
    main()
