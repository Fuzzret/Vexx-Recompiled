#!/usr/bin/env python3
"""Run the Windows build through the game's levels and report what happened.

    py -3 tools/level_tour.py [--exe Vexx.exe] [--secs 12] [--jobs 3] [--idle]
                              [--only TEXT] [--rounds N] [--env NAME=VALUE]
                              [--set vsync=0]

The levels are shared out over --jobs copies of the game, each with its own
save folder, so the player's saves are not touched. A made-up but repeatable
stream of pad input walks, jumps and attacks (--idle: none). For each level it
reports the load time and frame rate, and saves a screenshot; crashes, stalls
and [PBDIAG] lines are listed at the end. Output goes to --out.

With several copies running the frame rates only compare with each other; use
--jobs 1 to measure. Uses VEXX_TOUR and VEXX_BOOT_LEVEL (recomp_manual.c, main.c).
"""
import argparse
import ctypes
import os
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zlib
from ctypes import wintypes

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BOOT = r"data\levels\world1\split\ac1\ac1.atr"
# gate_beta is not a playable level to the menu's rule. The others are left over
# from development; the PS2 ones have no files on the Xbox disc, so the game stops.
# training_level_portal is a joining piece, black on its own.
SKIP = ("gate_beta", "_bak.atr", "_ps2\\", "belowps2",
        "training_level_portal")
TROUBLE = re.compile(r"\[STALL\] no frame|segment walk left|\[PBDIAG\]|combiner program .*FAILED|"
                     r"EXCEPTION|CRASH|ACCESS_VIOLATION|not enough|out of memory|\[X87\]", re.I)


def write_png(path, w, h, bgra):
    out = bytearray()
    for y in range(h):
        row = bgra[y * w * 4:(y + 1) * w * 4]
        rgb = bytearray(w * 3)
        rgb[0::3], rgb[1::3], rgb[2::3] = row[2::4], row[1::4], row[0::4]
        out += b"\0" + rgb

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(path, "wb") as fh:
        fh.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                 + chunk(b"IDAT", zlib.compress(bytes(out), 3)) + chunk(b"IEND", b""))


def window_of(pid):
    u = ctypes.windll.user32
    found = []

    @ctypes.WINFUNCTYPE(ctypes.c_bool, wintypes.HWND, wintypes.LPARAM)
    def cb(h, _):
        p = wintypes.DWORD()
        u.GetWindowThreadProcessId(h, ctypes.byref(p))
        if p.value == pid and u.IsWindowVisible(h):
            found.append(h)
        return True
    u.EnumWindows(cb, 0)
    return found[0] if found else None


def screenshot(pid, path):
    u, g = ctypes.windll.user32, ctypes.windll.gdi32
    for f in (u.GetDC, g.CreateCompatibleDC, g.CreateCompatibleBitmap, g.SelectObject):
        f.restype = ctypes.c_void_p
    h = window_of(pid)
    if not h:
        return
    r = wintypes.RECT()
    u.GetClientRect(wintypes.HWND(h), ctypes.byref(r))
    w, ht = r.right, r.bottom
    if w <= 0 or ht <= 0:
        return
    sdc = ctypes.c_void_p(u.GetDC(None))
    dc = ctypes.c_void_p(g.CreateCompatibleDC(sdc))
    bm = ctypes.c_void_p(g.CreateCompatibleBitmap(sdc, w, ht))
    old = ctypes.c_void_p(g.SelectObject(dc, bm))
    u.PrintWindow(wintypes.HWND(h), dc, 3)          # client area, composed content
    hdr = ctypes.create_string_buffer(struct.pack("<IiiHHIIiiII", 40, w, -ht, 1, 32, 0, 0, 0, 0, 0, 0) + b"\0" * 16)
    buf = ctypes.create_string_buffer(w * ht * 4)
    g.SelectObject(dc, old)
    g.GetDIBits(sdc, bm, 0, ht, buf, hdr, 0)
    g.DeleteObject(bm)
    g.DeleteDC(dc)
    u.ReleaseDC(None, sdc)
    write_png(path, w, ht, buf.raw)


def pad_movie(seed, frames=400000):
    """Walk about, look round, jump and attack. Never Start or Back."""
    rnd = random.Random(seed)
    f, lines = 600, ["# xboxrecomp pad movie 1", "0 p1 -"]
    while f < frames:
        t = []
        if rnd.random() < 0.85:
            t += ["lx=%d" % rnd.randint(-32000, 32000), "ly=%d" % rnd.randint(-12000, 32000)]
        if rnd.random() < 0.2:
            t.append("rx=%d" % rnd.randint(-32000, 32000))
        t += rnd.choices([[], ["a"], ["x"], ["b"], ["y"], ["rt"], ["lt"]], [5, 4, 3, 1, 1, 1, 1])[0]
        lines.append("%d p1 %s" % (f, " ".join(t) or "-"))
        f += rnd.randint(8, 70)
        if rnd.random() < 0.5:
            lines.append("%d p1 -" % f)
            f += rnd.randint(4, 12)
    lines.append("%d end" % f)
    return "\n".join(lines) + "\n"


class Run:
    def __init__(self, a, n, levels):
        self.a, self.n, self.levels = a, n, levels
        self.dir = tempfile.mkdtemp(prefix="vexx-tour-")
        shutil.copy(a.exe, os.path.join(self.dir, "Vexx.exe"))
        here = os.path.dirname(a.exe)               # Vexx_gles.exe needs its libraries
        for dll in os.listdir(here):
            if dll.lower().endswith(".dll"):
                shutil.copy(os.path.join(here, dll), self.dir)
        pdb = os.path.splitext(a.exe)[0] + ".pdb"
        if os.path.exists(pdb):
            shutil.copy(pdb, os.path.join(self.dir, "Vexx.pdb"))
        with open(os.path.join(self.dir, "vexx_settings.ini"), "w") as fh:
            fh.write("[audio]\nvolume=0\n[graphics]\n" + "\n".join(a.set) + "\n")
        with open(os.path.join(self.dir, "tour.txt"), "w") as fh:
            fh.write("\n".join(levels) + "\n")
        env = dict(os.environ, VEXX_GAME_DIR=a.game, VEXX_SAVE_DIR=os.path.join(self.dir, "saves"),
                   VEXX_BOOT_LEVEL=BOOT, VEXX_TOUR=os.path.join(self.dir, "tour.txt"),
                   VEXX_TOUR_SECS=str(a.secs), RECOMP_LOG_BRIEF="1")
        if not a.idle:
            movie = os.path.join(self.dir, "pad.txt")
            with open(movie, "w") as fh:
                fh.write(pad_movie(a.seed + n))
            env["RECOMP_PAD_MOVIE"] = movie
        env.update(e.split("=", 1) for e in a.env)
        self.log = os.path.join(a.out, "run%d.log" % n)
        self.out = open(self.log, "wb")
        self.p = subprocess.Popen([os.path.join(self.dir, "Vexx.exe")], cwd=self.dir, env=env,
                                  stdout=self.out, stderr=self.out)
        self.pos, self.now, self.shot_at, self.results, self.trouble = 0, "(start)", None, [], []
        self.last = time.time()
        self.done = False

    def poll(self):
        if self.done:
            return
        with open(self.log, "rb") as fh:
            fh.seek(self.pos)
            data = fh.read()
        data = data[:data.rfind(b"\n") + 1]
        self.pos += len(data)
        for line in data.decode("utf-8", "replace").splitlines():
            m = re.match(r"\[TOUR\] running (.*) after ([\d.]+) s", line)
            if m:
                self.now, self.load, self.last = m.group(1), float(m.group(2)), time.time()
                self.shot_at = time.time() + self.a.secs * 0.6
            m = re.match(r"\[TOUR\] done (.*): ([\d.]+) fps over [\d.]+ s, worst (\d+) ms, (\d+) over", line)
            if m:
                self.results.append((m.group(1), self.load, float(m.group(2)), int(m.group(3)), int(m.group(4))))
                self.last, self.shot_at = time.time(), None
                self.now = "loading after " + m.group(1)
            if line.startswith("[TOUR] finished"):
                self.finish(None)
                return
            if line.startswith("[LEVEL] the game queued") and "legalscreen" in line:
                self.finish("back at the title screen (the player ran out of lives)")
                return
            if TROUBLE.search(line) and len(self.trouble) < 200:
                self.trouble.append((self.now, line[:160]))
        if self.shot_at and time.time() > self.shot_at:
            self.shot_at = None
            name = os.path.splitext(self.now.replace("data\\levels\\", "").replace("\\", "-"))[0]
            screenshot(self.p.pid, os.path.join(self.a.out, name + ".png"))
        if self.p.poll() is not None:
            self.finish("the game exited with code 0x%X" % (self.p.returncode & 0xFFFFFFFF))
        elif time.time() - self.last > self.a.secs + 90:
            self.finish("no progress for %d s" % (self.a.secs + 90))

    def finish(self, why):
        self.done = True
        if why:
            self.trouble.append((self.now, "ENDED: " + why))
        if self.p.poll() is None:
            self.p.kill()
            self.p.wait()
        self.out.close()
        shutil.rmtree(self.dir, ignore_errors=True)
        left = self.levels[max(0, len(self.results) - 1):]
        # Go on after the level that ended it.
        self.rest = left[1:] if why else []


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--exe", default=os.path.join(ROOT, "vexx", "build", "Release", "Vexx.exe"))
    ap.add_argument("--game", default=os.path.join(ROOT, "xboxrecomp", "game_files"))
    ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "vexx-tour"))
    ap.add_argument("--secs", type=int, default=12)
    ap.add_argument("--jobs", type=int, default=3)
    ap.add_argument("--rounds", type=int, default=1)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--idle", action="store_true")
    ap.add_argument("--only", default="")
    ap.add_argument("--env", action="append", default=[])
    ap.add_argument("--set", action="append", default=[], help="a [graphics] setting")
    a = ap.parse_args()
    a.exe, a.game, a.out = map(os.path.abspath, (a.exe, a.game, a.out))
    os.makedirs(a.out, exist_ok=True)
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except AttributeError:
        sys.exit("Windows only")
    with open(os.path.join(a.game, "Game.txt"), encoding="latin-1") as fh:
        levels = [l.split('"')[1] for l in fh if l.startswith("*Level") and "\\world" in l]
    levels = [l for l in levels if not l.endswith(SKIP) and not any(s in l for s in SKIP) and a.only in l] * a.rounds
    t0, runs, n = time.time(), [], 0
    for i in range(a.jobs):
        if levels[i::a.jobs]:
            runs.append(Run(a, n, levels[i::a.jobs]))
            n += 1
            time.sleep(1)
    while any(not r.done for r in runs):
        for r in list(runs):
            was = r.done
            r.poll()
            if r.done and not was and r.rest:
                runs.append(Run(a, n, r.rest))
                n += 1
        time.sleep(0.3)
    print("%-62s %6s %6s %8s %7s" % ("level", "load s", "fps", "worst ms", ">25 ms"))
    for r in runs:
        for lv, load, fps, worst, slow in r.results:
            if lv != "(boot)":
                print("%-62s %6.1f %6.1f %8d %7d" % (lv.replace("data\\levels\\", ""), load, fps, worst, slow))
    done = sum(len([1 for x in r.results if x[0] != "(boot)"]) for r in runs)
    print("\n%d of %d levels in %.0f s" % (done, len(levels), time.time() - t0))
    for k, r in enumerate(runs):
        seen = {}
        for where, line in r.trouble:
            key = (where, re.sub(r"[0-9A-Fa-f]{4,}|\d+", "#", line))
            seen[key] = (seen.get(key, (0, line))[0] + 1, line)
        for (where, _), (c, line) in seen.items():
            print("run%d  %s  x%d  %s" % (k, where, c, line))


if __name__ == "__main__":
    main()
