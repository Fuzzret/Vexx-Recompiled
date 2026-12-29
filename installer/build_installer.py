#!/usr/bin/env python3
"""Build installer/dist/VexxSetup.exe.

    py -3 installer/build_installer.py           VexxSetup.exe (Windows)
    py -3 installer/build_installer.py --r36s    VexxR36SBuilder.exe

Needs git, CMake and Ninja, and the xboxrecomp/ clone (any clone of upstream:
only its public commits are used, plus the patches in patches/). The compiler,
Python and capstone that go into the setup are downloaded once, checked against
the hashes below, and kept in installer/cache/.

Nothing from the game goes in. The setup holds the tools and our own code
compiled; the game's part is made on the player's PC from their own disc.

Payload:
    python/         embeddable CPython + capstone
    toolchain/      the parts of llvm-mingw that compile C and link for x64
    translator/     xboxrecomp's Python tools, at the version the port is known
                    to work with (v0.16.0 + patches/xboxrecomp-translator-v0.16.patch)
    runtime/        toolkit runtime + vexx/src, compiled, no game code
    recompile.py, optimize_gen.py, recomp_manual.c, vexx_seeds.json, licenses/
    releases/       address tables of the other releases, one .json each, and
    <release>/      the same files and objects again, rewritten with them
                    (retarget.py)

The R36S builder is the same program with another toolchain (Arm's GCC, which
builds for the handheld), a sysroot/ with the arm64 libraries to link against
(r36s_sdk.py), and the launcher in port/.
"""
import hashlib
import io
import os
import shutil
import struct
import subprocess
import sys
import tarfile
import urllib.request
import zipfile

import r36s_sdk
import retarget

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CACHE = os.path.join(HERE, "cache")
BUILD = os.path.join(HERE, "build")
DIST = os.path.join(HERE, "dist")
TOOLKIT = os.path.join(ROOT, "xboxrecomp")

# Releases besides the North American one: installer/releases/<name>.json.
RELEASES = ("eu",)
RUNTIME_COMMIT = "e71693bb389e604cefd2f39dc35cc18b1a8ff5c2"     # v0.19.0, as in README.md
RUNTIME_PATCH = "xboxrecomp-local-changes.patch"
# The v0.19 translator's output differs in every file and is untested with
# Vexx (docs/recommendations.md), so the setup carries the older one. The patch
# adds our fix and upstream's two speed-ups of the disassembler (abc3124,
# ef9ee55): 33 minutes became 72 seconds, with the same result.
TRANSLATOR_COMMIT = "f0f8a461496a4f23d9b0aeaa284b8d70ba7ab82b"  # v0.16.0
TRANSLATOR_PATCH = "xboxrecomp-translator-v0.16.patch"

LLVM = "llvm-mingw-20261215-ucrt-x86_64"
DOWNLOADS = {
    "llvm.zip": (
        "https://github.com/mstorsjo/llvm-mingw/releases/download/20261215/" + LLVM + ".zip",
        "3a8a99a53ba23f48e8f9c41214e3170a97aeb1b0b7d9dd2eb4e2c514669a2797"),
    "python.zip": (
        "https://www.python.org/ftp/python/3.11.9/python-3.11.9-embed-amd64.zip",
        "009d6bf7e3b2ddca3d784fa09f90fe54336d5b60f0e0f305c37f400bf83cfd3b"),
    "capstone.whl": (
        "https://files.pythonhosted.org/packages/70/39/2138d890a8e827636b9de9924fbc8527fe83e38b6d26605b30ac55e30ebe/"
        "capstone-5.0.7-py3-none-win_amd64.whl",
        "4ab8bcb7da8f221ff45926ca168ca33e76f7237d06fbf3c10780002faa2670e1"),
}

RUNTIME_LIBS = ("xbox_kernel xbox_d3d8 xbox_dsound xbox_input xbox_input_map xbox_usb "
                "xbox_apu xbox_nv2a xbox_video host_time recomp_exit_hook").split()
# Headers the generated code can include. Their own includes are found by asking clang.
PROBE = "".join("#include <%s>\n" % h for h in (
    "stdint.h stddef.h stdio.h stdlib.h string.h math.h setjmp.h limits.h malloc.h "
    "stdbool.h emmintrin.h").split())
PROBE = "#define RECOMP_GENERATED_CODE\n#include \"recomp_types.h\"\n" + PROBE
TOOLCHAIN_BIN = ("ld.lld.exe libLLVM-23.dll libclang-cpp.dll libc++.dll libunwind.dll "
                 "libwinpthread-1.dll x86_64-w64-windows-gnu.cfg mingw32-common.cfg").split()


def run(args, cwd=None, **kw):
    print("  > " + " ".join(os.path.basename(a) if i == 0 else a for i, a in enumerate(args))[:150], flush=True)
    p = subprocess.run(args, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, **kw)
    if p.returncode:
        sys.exit(p.stdout.decode("utf-8", "replace")[-6000:] + "\nFAILED: " + " ".join(args))
    return p.stdout


def fetch(name, url=None, want=None):
    if url is None:
        url, want = DOWNLOADS[name]
    path = os.path.join(CACHE, name)
    if not os.path.exists(path):
        print("  downloading " + url, flush=True)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with urllib.request.urlopen(url) as r, open(path + ".part", "wb") as out:
            shutil.copyfileobj(r, out, 1 << 20)
        os.replace(path + ".part", path)
    h = hashlib.sha256()
    with open(path, "rb") as fh:
        for b in iter(lambda: fh.read(1 << 20), b""):
            h.update(b)
    if h.hexdigest() != want:
        os.remove(path)
        sys.exit("%s: wrong hash %s, wanted %s (deleted; run again)" % (name, h.hexdigest(), want))
    return path


def checkout(commit, patch, dest, paths):
    """The toolkit at a public commit plus one of our patches, in dest."""
    data = subprocess.run(["git", "-c", "core.autocrlf=false", "-C", TOOLKIT, "archive", commit] + paths,
                          stdout=subprocess.PIPE, check=True).stdout
    os.makedirs(dest)
    with tarfile.open(fileobj=io.BytesIO(data)) as t:
        t.extractall(dest, filter="data")
    # A repository of its own, or git apply would look at the one around it.
    run(["git", "init", "-q", "."], dest)
    includes = ["--include=%s/*" % p for p in paths if os.path.isdir(os.path.join(dest, p))]
    run(["git", "apply", "--ignore-whitespace", "--whitespace=nowarn"] + includes
        + [os.path.join(ROOT, "patches", patch)], dest)


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst)


def llvm_toolchain():
    print("toolchain")
    llvm_zip = fetch("llvm.zip")
    full = os.path.join(CACHE, LLVM)
    if not os.path.exists(os.path.join(full, "ok")):
        shutil.rmtree(full, ignore_errors=True)
        with zipfile.ZipFile(llvm_zip) as z:
            z.extractall(CACHE)
        open(os.path.join(full, "ok"), "w").close()
    return full


def release_runtimes(pay, proj, obj, objects):
    """The files with addresses in them, rewritten and compiled once per
    release, into <release>/runtime/."""
    for r in RELEASES:
        table = os.path.join(HERE, "releases", r + ".json")
        for f in objects:
            src = f.rsplit(".", 1)[0]
            retarget.convert(table, os.path.join(ROOT, "vexx", "src", src), os.path.join(proj, "src", src))
        run(["cmake", "--build", obj, "--target", "vexx_glue"])
        for d, _, files in os.walk(obj):
            for f in files:
                if f in objects and "vexx_glue.dir" in d:
                    copy(os.path.join(d, f), os.path.join(pay, r, "runtime", f))


def windows_runtime(pay, proj, obj, full, clang):
    run(["cmake", "-S", proj, "-B", obj, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_C_COMPILER=" + clang])
    run(["cmake", "--build", obj, "--target", "vexx_glue"] + RUNTIME_LIBS)
    found = {}
    for d, _, files in os.walk(obj):
        for f in files:
            if f.endswith(".a") or (f.endswith(".obj") and "vexx_glue.dir" in d):
                found[f] = os.path.join(d, f)
    want = ["lib%s.a" % l for l in RUNTIME_LIBS] + ["main.c.obj", "recomp_manual.c.obj", "nv2a_d3d11_backend.c.obj"]
    for f in want:
        copy(found[f], os.path.join(pay, "runtime", f))
    release_runtimes(pay, proj, obj, ["main.c.obj", "recomp_manual.c.obj"])
    rc = os.path.join(BUILD, "vexx.rc")
    with open(rc, "w") as fh:
        fh.write('1 24 "Vexx.manifest"\n')
    run([os.path.join(full, "bin", "x86_64-w64-mingw32-windres.exe"), "-I", HERE, rc,
         "-o", os.path.join(pay, "runtime", "vexx.rc.o")], HERE)


def trimmed_llvm(pay, tr, full, clang):
    types = os.path.join("templates", "runtime", "recomp_types.h")
    print("trimmed toolchain")
    tc = os.path.join(pay, "toolchain")
    for f in TOOLCHAIN_BIN:
        copy(os.path.join(full, "bin", f), os.path.join(tc, "bin", f))
    # bin/clang.exe there is a small wrapper that starts this one.
    copy(os.path.join(full, "bin", "clang-23.exe"), os.path.join(tc, "bin", "clang.exe"))
    probe = os.path.join(BUILD, "probe.c")
    with open(probe, "w") as fh:
        fh.write(PROBE)
    deps = run([clang, "-M", "-I", os.path.dirname(os.path.join(tr, types)), probe]).decode()
    base = os.path.normcase(os.path.realpath(full)) + os.sep
    n = 0
    for w in deps.replace("\\\r\n", " ").replace("\\\n", " ").replace("\\ ", "\0").split():
        p = os.path.realpath(w.replace("\0", " "))
        if os.path.normcase(p).startswith(base):
            copy(p, os.path.join(tc, p[len(base):]))
            n += 1
    if n < 20:
        sys.exit("found only %d compiler headers" % n)
    # Import libraries are small; the C++ and sanitizer ones are not needed.
    lib = os.path.join("x86_64-w64-mingw32", "lib")
    for f in os.listdir(os.path.join(full, lib)):
        if f.endswith((".a", ".o")) and not f.startswith(("libc++", "libomp", "liblldb")):
            copy(os.path.join(full, lib, f), os.path.join(tc, lib, f))
    for d, _, files in os.walk(os.path.join(full, "lib", "clang")):
        for f in files:
            if f in ("libclang_rt.builtins-x86_64.a", "libclang_rt.builtins.a") and "aarch64" not in d:
                copy(os.path.join(d, f), os.path.join(tc, os.path.relpath(os.path.join(d, f), full)))


def r36s_toolchain():
    print("toolchain")
    archive = fetch(os.path.join("r36s", r36s_sdk.GCC + ".tar.xz"), *r36s_sdk.GCC_DOWNLOAD)
    gcc = r36s_sdk.unpack_gcc(archive, os.path.join(CACHE, "r36s"))
    debs = [fetch(os.path.join("r36s", p.rsplit("/", 1)[1]), r36s_sdk.DEBIAN + p, h)
            for p, h in r36s_sdk.PACKAGES]
    sysroot = os.path.join(BUILD, "sysroot")
    r36s_sdk.make_sysroot(debs, sysroot)
    return gcc, sysroot


def r36s_runtime(pay, proj, obj, gcc, sysroot):
    libs = [l for l in RUNTIME_LIBS if l != "xbox_d3d8"] + ["platform"]     # Win32 calls, on Linux
    run(["cmake", "-S", proj, "-B", obj, "-G", "Ninja", "-DCMAKE_BUILD_TYPE=Release",
         "-DCMAKE_SKIP_RPATH=ON",
         "-DCMAKE_TOOLCHAIN_FILE=" + os.path.join(ROOT, "vexx", "cmake", "aarch64-debian-sysroot.cmake").replace("\\", "/"),
         "-DVEXX_GCC=" + gcc.replace("\\", "/"), "-DVEXX_SYSROOT=" + sysroot.replace("\\", "/")])
    run(["cmake", "--build", obj, "--target", "vexx_glue"] + libs)
    found = {}
    for d, _, files in os.walk(obj):
        for f in files:
            if f.endswith(".a") or (f.endswith(".o") and "vexx_glue.dir" in d):
                found[f] = os.path.join(d, f)
    want = ["lib%s.a" % l for l in libs] + ["main_posix.c.o", "recomp_manual.c.o", "nv2a_gles_backend.c.o"]
    for f in want:
        copy(found[f], os.path.join(pay, "runtime", f))
    release_runtimes(pay, proj, obj, ["main_posix.c.o", "recomp_manual.c.o"])


def r36s_payload(pay, rt, gcc, sysroot):
    print("trimmed toolchain")
    tc = os.path.join(pay, "toolchain")
    triple, version = "aarch64-none-linux-gnu", "10.3.1"
    for f in ("bin/%s-gcc.exe" % triple, "%s/bin/as.exe" % triple, "%s/bin/ld.exe" % triple,
              "%s/lib64/libgcc_s.so" % triple, "%s/lib64/libgcc_s.so.1" % triple,
              "libexec/gcc/%s/%s/cc1.exe" % (triple, version),
              "libexec/gcc/%s/%s/collect2.exe" % (triple, version)):
        copy(os.path.join(gcc, f), os.path.join(tc, f))
    lib = os.path.join("lib", "gcc", triple, version)
    for f in ("crtbeginS.o", "crtendS.o", "libgcc.a", "libgcc_eh.a"):
        copy(os.path.join(gcc, lib, f), os.path.join(tc, lib, f))
    for d in ("include", "include-fixed"):
        shutil.copytree(os.path.join(gcc, lib, d), os.path.join(tc, lib, d))

    # Headers, and of the libraries only what the program is linked with.
    shutil.copytree(os.path.join(sysroot, "usr", "include"), os.path.join(pay, "sysroot", "usr", "include"))
    for d in ("usr/lib/aarch64-linux-gnu", "lib/aarch64-linux-gnu"):
        for f in os.listdir(os.path.join(sysroot, d)):
            if f.startswith(("crt", "Scrt", "ld-", "libc.", "libc-", "libc_nonshared", "libm.", "libm-",
                             "libmvec", "libpthread", "libdl", "libSDL2", "libGLESv2", "libGLdispatch",
                             "libcrypto")) and not f.endswith((".a", ".o")) or f in (
                             "crt1.o", "Scrt1.o", "crti.o", "crtn.o", "libc_nonshared.a",
                             "libpthread_nonshared.a", "libmvec_nonshared.a"):
                copy(os.path.join(sysroot, d, f), os.path.join(pay, "sysroot", d, f))
    copy(os.path.join(sysroot, "lib", "ld-linux-aarch64.so.1"),
         os.path.join(pay, "sysroot", "lib", "ld-linux-aarch64.so.1"))

    copy(os.path.join(rt, "src", "kernel", "recomp_host_regs.h"),
         os.path.join(pay, "include", "recomp_host_regs.h"))
    # A shell script with Windows line ends does not start on the handheld.
    for src, name in ((("r36s", "port", "Vexx.sh"), "Vexx.sh"), (("r36s", "port", "vexx", "README.md"), "README.md")):
        with open(os.path.join(ROOT, *src), "rb") as fh:
            data = fh.read().replace(b"\r\n", b"\n")
        os.makedirs(os.path.join(pay, "port"), exist_ok=True)
        with open(os.path.join(pay, "port", name), "wb") as fh:
            fh.write(data)


def main():
    r36s = "--r36s" in sys.argv[1:]
    pay = os.path.join(BUILD, "payload")
    if os.path.exists(BUILD):
        def writable(func, path, _):            # git marks its objects read-only
            os.chmod(path, 0o700)
            func(path)
        shutil.rmtree(BUILD, onerror=writable)
    os.makedirs(pay)
    py_zip, cap_whl = fetch("python.zip"), fetch("capstone.whl")

    if not r36s:
        full = llvm_toolchain()
        clang = os.path.join(full, "bin", "x86_64-w64-mingw32-clang.exe")
    else:
        gcc, sysroot = r36s_toolchain()
    print("translator")
    tr = os.path.join(BUILD, "translator")
    checkout(TRANSLATOR_COMMIT, TRANSLATOR_PATCH, tr, ["tools", "templates"])
    for d, _, files in os.walk(os.path.join(tr, "tools")):
        for f in files:
            rel = os.path.relpath(os.path.join(d, f), tr)
            if not f.startswith("test_") and f.endswith((".py", ".json")):
                copy(os.path.join(tr, rel), os.path.join(pay, "translator", rel))
    types = os.path.join("templates", "runtime", "recomp_types.h")
    copy(os.path.join(tr, types), os.path.join(pay, "translator", types))

    print("runtime")
    rt = os.path.join(BUILD, "xboxrecomp")
    checkout(RUNTIME_COMMIT, RUNTIME_PATCH, rt,
             ["src", "include", "cmake", "tests", "CMakeLists.txt", "LICENSE", "LICENSES", "NOTICE"])
    # vexx/ without the generated code, so that none can get in.
    proj = os.path.join(BUILD, "vexx")
    shutil.copytree(os.path.join(ROOT, "vexx", "src"), os.path.join(proj, "src"),
                    ignore=lambda d, names: [n for n in names if n.startswith("gen") or n.endswith(".orig")])
    copy(os.path.join(ROOT, "vexx", "CMakeLists.txt"), os.path.join(proj, "CMakeLists.txt"))
    obj = os.path.join(BUILD, "obj")
    if r36s:
        r36s_runtime(pay, proj, obj, gcc, sysroot)
    else:
        windows_runtime(pay, proj, obj, full, clang)

    if r36s:
        r36s_payload(pay, rt, gcc, sysroot)
    else:
        trimmed_llvm(pay, tr, full, clang)

    print("python")
    with zipfile.ZipFile(py_zip) as z:
        for i in z.namelist():
            # No network, database or test modules: the tools do not use them.
            if not i.startswith(("libcrypto", "libssl", "sqlite3", "_ssl", "_sqlite3", "_msi", "winsound", "python.cat")):
                z.extract(i, os.path.join(pay, "python"))
    with open(os.path.join(pay, "python", "python311._pth"), "w") as fh:
        fh.write("python311.zip\n.\n../translator\n")
    with zipfile.ZipFile(cap_whl) as z:
        for i in z.namelist():
            if i.startswith("capstone/") and "/include/" not in i and not i.endswith(".lib"):
                z.extract(i, os.path.join(pay, "python"))

    print("licences")
    lic = os.path.join(pay, "licenses")
    copy(os.path.join(ROOT, "LICENSE"), os.path.join(lic, "Vexx-Recompiled.txt"))
    copy(os.path.join(rt, "LICENSE"), os.path.join(lic, "XboxRecomp.txt"))
    copy(os.path.join(rt, "NOTICE"), os.path.join(lic, "XboxRecomp-NOTICE.txt"))
    copy(os.path.join(rt, "LICENSES", "LGPL-2.1.txt"), os.path.join(lic, "LGPL-2.1.txt"))
    if r36s:
        # GPL compiler, LGPL C library: say where their source is.
        for d in os.listdir(os.path.join(sysroot, "usr", "share", "doc")):
            c = os.path.join(sysroot, "usr", "share", "doc", d, "copyright")
            if os.path.isfile(c):
                copy(c, os.path.join(lic, "debian-" + d + ".txt"))
        with open(os.path.join(lic, "COMPILER-SOURCE.txt"), "w", newline="\r\n") as fh:
            fh.write("The compiler is Arm's GNU Toolchain 10.3-2021.07 (GCC and binutils, GPL 3).\n"
                     "Its source is on the page it was downloaded from:\n"
                     "    https://developer.arm.com/downloads/-/gnu-a\n"
                     "The libraries it links against are Debian 11's; their source:\n"
                     "    " + r36s_sdk.DEBIAN + "\n")
    else:
        copy(os.path.join(full, "LICENSE.TXT"), os.path.join(lic, "llvm-mingw.txt"))
    copy(os.path.join(pay, "python", "LICENSE.txt"), os.path.join(lic, "Python.txt"))
    copy(os.path.join(ROOT, "patches", RUNTIME_PATCH), os.path.join(lic, RUNTIME_PATCH))
    with zipfile.ZipFile(cap_whl) as z:
        for i in z.namelist():
            if ".dist-info/" in i and "LICENSE" in i.upper() and not i.endswith("/"):
                with open(os.path.join(lic, "capstone-" + os.path.basename(i)), "wb") as fh:
                    fh.write(z.read(i))
    with open(os.path.join(lic, "SOURCE.txt"), "w", newline="\r\n") as fh:
        fh.write("The game program contains the XboxRecomp runtime, parts of which come from xemu and are\n"
                 "under the LGPL 2.1 (see XboxRecomp-NOTICE.txt). Its source:\n"
                 "    https://github.com/sp00nznet/xboxrecomp at commit\n    " + RUNTIME_COMMIT + "\n"
                 "with " + RUNTIME_PATCH + " (in this folder) applied.\n")

    for f in ("recompile.py", "vexx_seeds.json"):
        copy(os.path.join(HERE, f), os.path.join(pay, f))
    copy(os.path.join(ROOT, "tools", "optimize_gen.py"), os.path.join(pay, "optimize_gen.py"))
    copy(os.path.join(ROOT, "vexx", "src", "recomp_manual.c"), os.path.join(pay, "recomp_manual.c"))

    for r in RELEASES:
        table = os.path.join(HERE, "releases", r + ".json")
        copy(table, os.path.join(pay, "releases", r + ".json"))
        for src in (("installer", "vexx_seeds.json"), ("tools", "optimize_gen.py"),
                    ("vexx", "src", "recomp_manual.c")):
            retarget.convert(table, os.path.join(ROOT, *src), os.path.join(pay, r, src[-1]))

    print("setup program")
    files = sorted(os.path.relpath(os.path.join(d, f), pay) for d, _, fs in os.walk(pay) for f in fs)
    bad = [f for f in files if f.lower().endswith((".xbe", ".tre", ".xmv", ".iso", ".xbx"))
           or os.path.basename(f).startswith(("recomp_0", "recomp_dispatch", "recomp_funcs"))]
    if bad:
        sys.exit("game files or generated code in the payload: %s" % bad)
    name = "VexxR36SBuilder.exe" if r36s else "VexxSetup.exe"
    csc = os.path.join(os.environ["WINDIR"], "Microsoft.NET", "Framework64", "v4.0.30319", "csc.exe")
    stub = os.path.join(BUILD, name)
    run([csc, "/nologo", "/target:winexe", "/platform:x64", "/optimize+", "/out:" + stub,
         "/win32manifest:" + os.path.join(HERE, "VexxSetup.manifest"),
         "/r:System.IO.Compression.dll", "/r:System.IO.Compression.FileSystem.dll",
         os.path.join(HERE, "VexxSetup.cs")] + (["/define:R36S", os.path.join(HERE, "VexxR36S.cs")] if r36s else []))
    zpath = os.path.join(BUILD, "payload.zip")
    with zipfile.ZipFile(zpath, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        for f in files:
            z.write(os.path.join(pay, f), f.replace(os.sep, "/"))
    os.makedirs(DIST, exist_ok=True)
    out = os.path.join(DIST, name)
    with open(out, "wb") as o:
        for part in (stub, zpath):
            with open(part, "rb") as i:
                shutil.copyfileobj(i, o, 1 << 20)
        o.write(struct.pack("<q", os.path.getsize(zpath)) + b"VEXXPAY1")
    size = sum(os.path.getsize(os.path.join(pay, f)) for f in files)
    print("%s: %.1f MB (%d files, %.0f MB unpacked)" % (out, os.path.getsize(out) / 1e6, len(files), size / 1e6))


if __name__ == "__main__":
    main()
