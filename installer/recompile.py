#!/usr/bin/env python3
"""The part of VexxSetup.exe that turns a disc image into the game.

    python recompile.py GAME.iso DEST_DIR

Runs from the unpacked payload (see build_installer.py for its layout), with
the payload folder as the working directory, on the bundled Python and clang.
Writes DEST_DIR/Vexx/ (the disc's files), DEST_DIR/Vexx.exe and Vexx.pdb.

For the setup window it prints
    @@P <percent> <text>    progress
    @@E <text>              what went wrong, in words for the player
Everything else on stdout is for the log.
"""
import hashlib
import math
import os
import shutil
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

HERE = os.path.dirname(os.path.abspath(__file__))
TRANSLATOR = os.path.join(HERE, "translator")
sys.path.insert(0, TRANSLATOR)

# default.xbe of the releases this port is made for. The function seeds, the
# hand-written overrides and the entry point are addresses in this program, so
# another release would build and then crash.
KNOWN_XBE = {
    "323382d5e3e083a2668ca3dbe078afdd333c32edf932793b73f5799f9eaaae31": "Vexx (Xbox)",
}

# Rough seconds per stage on a 2020s desktop; only their ratio matters.
STAGES = [("copy", 12), ("parse", 1), ("disasm", 72), ("func_id", 2), ("abi", 2),
          ("recomp", 87), ("optimise", 8), ("compile", 25), ("link", 3)]
CFLAGS = ["-O3", "-DNDEBUG", "-std=gnu11", "-DWIN32_LEAN_AND_MEAN", "-DNOMINMAX",
          "-fno-math-errno", "-fno-trapping-math", "-ftls-model=local-exec", "-w"]
SYSLIBS = ("d3d11 dxgi dxguid d3dcompiler xinput1_4 winmm dbghelp bcrypt xaudio2_8 "
           "mfplat mfreadwrite mfuuid mf ole32 oleaut32 uuid shell32 advapi32 gdi32 "
           "user32 kernel32 m").split()


class Problem(Exception):
    """A failure with a message meant for the player."""


_last = [-1.0]


def progress(stage, frac, text):
    total = sum(s for _, s in STAGES)
    done = 0
    for name, secs in STAGES:
        if name == stage:
            done += secs * max(0.0, min(1.0, frac))
            break
        done += secs
    pct = max(_last[0], 100.0 * done / total)
    _last[0] = pct
    print("@@P %.1f %s" % (pct, text), flush=True)


def run_stage(stage, text, args, cwd):
    """Run one tool. It cannot say how far it is, so the bar follows the clock,
    slowing down as it nears the end of the stage."""
    expect = dict(STAGES)[stage]
    stop = threading.Event()

    def tick():
        t0 = time.time()
        while not stop.wait(0.5):
            progress(stage, 1 - math.exp(-1.6 * (time.time() - t0) / expect), text)

    progress(stage, 0, text)
    t = threading.Thread(target=tick, daemon=True)
    t.start()
    t0 = time.time()
    p = subprocess.run([sys.executable, "-X", "utf8"] + args, cwd=cwd,
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    stop.set()
    t.join()
    out = p.stdout.decode("utf-8", "replace").replace("\r", "\n").splitlines()
    print("--- %s: exit %d, %.1f s" % (stage, p.returncode, time.time() - t0))
    # The tools' own progress lines would fill the log.
    print("\n".join(out[-40:] if p.returncode else out[-3:]), flush=True)
    if p.returncode:
        raise Problem("Translating the game failed (%s)." % stage)
    progress(stage, 1, text)


def safe_component(name):
    return name not in ("", ".", "..") and not any(c in name for c in '/\\:*?"<>|')


def copy_disc(iso_path, game_dir):
    """Check the image, then copy its files. Returns their relative paths."""
    from tools.xiso.xdvdfs import Xiso, XisoError
    text = "Checking the disc image"
    progress("copy", 0, text)
    try:
        iso = Xiso(iso_path)
    except XisoError:
        raise Problem("This file is not an Xbox disc image. Choose the .iso of your Vexx "
                      "disc (if it is inside a .zip or .7z, unpack it first).")
    except OSError as e:
        raise Problem("The disc image could not be opened: %s" % (e.strerror or e))
    with iso:
        xbe = iso.find("default.xbe")
        if xbe is None:
            raise Problem("There is no game in this disc image. The file may be incomplete.")
        digest = hashlib.sha256(iso.read(xbe)).hexdigest()
        print("default.xbe %d bytes, sha256 %s" % (xbe.size, digest))
        if digest not in KNOWN_XBE:
            raise Problem("This disc image is not the Vexx release this port was made for. "
                          "It may be another game, another region, or a modified copy.\n\n"
                          "default.xbe: %s" % digest)
        files = []
        for d, e in iso.walk():
            parts = (d.split("/") if d else []) + [e.name]
            if parts[0].lower() == "$systemupdate":     # the console's, not the game's
                continue
            if not all(safe_component(p) for p in parts):
                raise Problem("The disc image is damaged (bad file name %r)." % "/".join(parts))
            files.append((parts, e))
        # Before copying, so that a cancelled setup knows what to take away.
        with open(os.path.join(HERE, "game_files.txt"), "w", encoding="utf-8") as fh:
            fh.write("\n".join("\\".join(p) for p, _ in files) + "\n")
        total = sum(e.size for _, e in files) or 1
        done = 0
        # Each file is written here and then moved into place, so that an
        # update stopped half way leaves no half file in a game that worked.
        part = os.path.join(HERE, "copy.part")
        for parts, e in files:
            progress("copy", done / total, "Copying the game files")
            try:
                iso.extract(e, part)
            except XisoError:
                raise Problem("The disc image is incomplete: it ends inside %s." % e.name)
            dest = os.path.join(game_dir, *parts)
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            os.replace(part, dest)
            done += e.size
        progress("copy", 1, "Copying the game files")
        print("copied %d files, %d bytes" % (len(files), total))


def memory_gb():
    import ctypes

    class MEM(ctypes.Structure):
        _fields_ = [("len", ctypes.c_uint32), ("load", ctypes.c_uint32)] + [
            (n, ctypes.c_uint64) for n in ("total", "avail", "tpf", "apf", "tv", "av", "aev")]
    m = MEM()
    m.len = ctypes.sizeof(m)
    ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m))
    return m.avail / 2.0 ** 30


def clang(args):
    # Relative paths, from HERE: nothing depends on what the folder is called.
    return subprocess.run([os.path.join(HERE, "toolchain", "bin", "clang.exe"),
                           "--target=x86_64-w64-mingw32"] + args, cwd=HERE,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT)


def build(dest):
    gen = os.path.join(HERE, "gen_opt")
    sources = sorted((f for f in os.listdir(gen) if f.endswith(".c")),
                     key=lambda f: -os.path.getsize(os.path.join(gen, f)))
    os.makedirs(os.path.join(HERE, "obj"), exist_ok=True)
    # One compiler takes up to about half a gigabyte on the largest files.
    jobs = max(1, min(os.cpu_count() or 2, int(memory_gb() / 0.6)))
    text = "Building the game for this PC"
    print("--- compile: %d files, %d at a time" % (len(sources), jobs))
    progress("compile", 0, text)
    t0 = time.time()

    def one(f):
        return f, clang(CFLAGS + ["-c", "gen_opt/" + f, "-o", "obj/" + f[:-2] + ".o"])

    with ThreadPoolExecutor(jobs) as pool:
        futures = [pool.submit(one, f) for f in sources]
        for n, fut in enumerate(as_completed(futures), 1):
            f, p = fut.result()
            if p.returncode:
                for other in futures:
                    other.cancel()
                print(f, p.stdout.decode("utf-8", "replace")[-4000:])
                raise Problem("Building the game failed (%s)." % f)
            progress("compile", n / len(sources), text)
    print("compiled in %.1f s" % (time.time() - t0))

    progress("link", 0, text)
    rt = sorted(os.listdir(os.path.join(HERE, "runtime")))
    lines = ["obj/" + f[:-2] + ".o" for f in sources]
    lines += ["runtime/" + f for f in rt if f.endswith((".o", ".obj"))]
    lines += ["-Wl,--start-group"] + ["runtime/" + f for f in rt if f.endswith(".a")]
    lines += ["-Wl,--end-group"] + ["-l" + l for l in SYSLIBS]
    with open(os.path.join(HERE, "link.rsp"), "w", encoding="utf-8") as fh:
        fh.write("\n".join(lines))
    # The PDB lets the game's crash log name functions.
    p = clang(["-mwindows", "-Wl,--pdb=Vexx.pdb", "@link.rsp", "-o", "Vexx.exe"])
    print("--- link: exit %d\n%s" % (p.returncode, p.stdout.decode("utf-8", "replace")[-4000:]))
    if p.returncode:
        raise Problem("Building the game failed (link).")
    for f in ("Vexx.exe", "Vexx.pdb"):
        try:
            os.replace(os.path.join(HERE, f), os.path.join(dest, f))   # moved, all or nothing
        except PermissionError:
            raise Problem("%s could not be replaced. Close Vexx if it is running, "
                          "then try again." % f)
    progress("link", 1, "Finishing")


def main():
    iso, dest = sys.argv[1], os.path.abspath(sys.argv[2])
    game = os.path.join(dest, "Vexx")
    copy_disc(iso, game)

    # The tools name their output after the folder they run in.
    work = os.path.join(TRANSLATOR, "game")
    os.makedirs(work, exist_ok=True)
    shutil.copyfile(os.path.join(game, "default.xbe"), os.path.join(work, "default.xbe"))
    shutil.copyfile(os.path.join(HERE, "vexx_seeds.json"), os.path.join(work, "vexx_seeds.json"))
    xbe = "game/default.xbe"
    text = "Translating the game's code (takes a few minutes)"
    run_stage("parse", text, ["-m", "tools.xbe_parser", xbe, "--json", "game/analysis.json"], TRANSLATOR)
    run_stage("disasm", text, ["-m", "tools.disasm", xbe, "--analysis-json", "game/analysis.json",
                               "--seed-functions", "game/vexx_seeds.json", "--force"], TRANSLATOR)
    run_stage("func_id", text, ["-m", "tools.func_id", xbe], TRANSLATOR)
    run_stage("abi", text, ["-m", "tools.abi_analysis", xbe], TRANSLATOR)
    run_stage("recomp", text, ["-m", "tools.recomp", xbe, "--all", "--split", "250",
                               "--gen-dir", os.path.join(HERE, "gen"),
                               "--exclude-manual", os.path.join(HERE, "recomp_manual.c")], TRANSLATOR)
    run_stage("optimise", text, [os.path.join(HERE, "optimize_gen.py"), "gen", "gen_opt"], HERE)
    build(dest)
    print("@@P 100 Done", flush=True)


if __name__ == "__main__":
    try:
        main()
    except Problem as e:
        print("@@E " + str(e).replace("\n", "\\n"), flush=True)
        sys.exit(2)
    except OSError as e:
        import traceback
        traceback.print_exc(file=sys.stdout)
        msg = "The disk is full." if e.errno == 28 else "A file could not be read or written: %s" % e
        print("@@E " + msg, flush=True)
        sys.exit(3)
