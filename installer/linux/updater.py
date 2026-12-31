#!/usr/bin/env python3
"""Updates an installed copy of Vexx - Recompiled on Linux.

    python3 updater.py            look now, and ask before installing
    python3 updater.py --yes      install the newest version without asking
    python3 updater.py --launch   the launcher's quiet check, once a day

Asks GitHub for the project's releases. A newer installer is downloaded,
checked against the hash GitHub holds for it, and run over this copy: it
rebuilds the game from the game files already here, so no disc image is
needed. If anything fails, the installed version stays as it was.
"""
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import time
import urllib.request

HERE = os.path.dirname(os.path.abspath(__file__))
TITLE = "Vexx - Recompiled"
ASSET = "VexxSetup-Linux.run"
API = os.environ.get("VEXX_UPDATE_API") or "https://api.github.com/repos/Fuzzret/Vexx-Recompiled/releases?per_page=20"
PAGE = "https://github.com/Fuzzret/Vexx-Recompiled/releases"
EVERY = 24 * 3600
VERSION = re.compile(r"v(\d+)\.(\d+)\.(\d+)(?:-[a-z]+\.(\d+))?$")


def order(tag):
    """v0.1.0-beta.8 < v0.1.0-beta.10 < v0.1.0. None for anything else."""
    m = VERSION.match(tag or "")
    if not m:
        return None
    major, minor, patch, pre = m.groups()
    return (int(major), int(minor), int(patch), pre is None, int(pre or 0))


def current():
    with open(os.path.join(HERE, "VERSION"), encoding="utf-8") as fh:
        return fh.read().strip()


def request(url, timeout):
    req = urllib.request.Request(url, headers={"User-Agent": "vexx-updater",
                                               "Accept": "application/vnd.github+json"})
    return urllib.request.urlopen(req, timeout=timeout)


def newest(timeout):
    """(tag, asset) of the newest release with a Linux installer."""
    with request(API, timeout) as r:
        releases = json.load(r)
    best = None
    for rel in releases:
        key = order(rel.get("tag_name"))
        if key is None or rel.get("draft"):
            continue
        for asset in rel.get("assets", []):
            if asset.get("name") == ASSET and (best is None or key > best[0]):
                best = (key, rel["tag_name"], asset)
    return (best[1], best[2]) if best else (None, None)


def disabled():
    try:
        with open(os.path.join(HERE, "updater.conf"), encoding="utf-8") as fh:
            return any(line.strip().replace(" ", "") == "updates=off" for line in fh)
    except OSError:
        return False


def desktop():
    return bool(os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))


def ask(question):
    """True, False, or None when there is no way to ask."""
    if sys.stdin.isatty() and sys.stdout.isatty():
        try:
            return input(question + " [y/N] ").strip().lower() in ("y", "yes")
        except (EOFError, KeyboardInterrupt):
            print()
            return False
    if desktop():
        for args in (["zenity", "--question", "--no-markup", "--title=" + TITLE, "--width=420",
                      "--text=" + question, "--ok-label=Update", "--cancel-label=Not now"],
                     ["kdialog", "--title", TITLE, "--yesno", question]):
            if shutil.which(args[0]):
                return subprocess.run(args, stderr=subprocess.DEVNULL).returncode == 0
    return None


def say(text):
    print(text, flush=True)
    if desktop() and not sys.stdout.isatty():
        for args in (["zenity", "--info", "--no-markup", "--title=" + TITLE, "--width=420", "--text=" + text],
                     ["kdialog", "--title", TITLE, "--msgbox", text]):
            if shutil.which(args[0]):
                subprocess.run(args, stderr=subprocess.DEVNULL)
                return


def download(asset, path):
    digest = asset.get("digest") or ""
    if not digest.startswith("sha256:"):
        raise RuntimeError("GitHub gave no hash for the download, so it was not installed")
    h = hashlib.sha256()
    total, done = asset.get("size") or 0, 0
    with request(asset["browser_download_url"], 60) as r, open(path + ".part", "wb") as out:
        while True:
            block = r.read(1 << 20)
            if not block:
                break
            out.write(block)
            h.update(block)
            done += len(block)
            if total and sys.stdout.isatty():
                print("\rDownloading %3d%% of %.0f MB" % (done * 100 // total, total / 1e6), end="", flush=True)
    if sys.stdout.isatty():
        print()
    if h.hexdigest() != digest[len("sha256:"):]:
        os.remove(path + ".part")
        raise RuntimeError("the download does not match its hash (try again)")
    os.replace(path + ".part", path)


def install(tag, asset):
    folder = os.path.join(HERE, "update")
    os.makedirs(folder, exist_ok=True)
    path = os.path.join(folder, ASSET)
    try:
        print("Getting %s..." % tag, flush=True)
        download(asset, path)
        # The installer shows its own progress, and says what went wrong.
        return subprocess.run(["sh", path, "--update", "--from-updater", "--dir", HERE]).returncode
    finally:
        shutil.rmtree(folder, ignore_errors=True)


def launch_check():
    """Quiet unless there is something to say: a game must start offline too."""
    stamp = os.path.join(HERE, ".last-update-check")
    try:
        if disabled() or time.time() - os.path.getmtime(stamp) < EVERY:
            return 0
    except OSError:
        pass
    with open(stamp, "w"):
        pass
    have = current()
    tag, asset = newest(4)
    if not tag or order(have) is None or order(tag) <= order(have):
        return 0
    answer = ask("Vexx %s is out (you have %s).\nInstall it now? It takes a few minutes." % (tag, have))
    if answer:
        if install(tag, asset):
            say("The update did not finish; the version you had still works.")
    elif answer is None and shutil.which("notify-send"):
        subprocess.run(["notify-send", TITLE, "Version %s is out: %s" % (tag, PAGE)],
                       stderr=subprocess.DEVNULL)
    return 0


def main():
    args = sys.argv[1:]
    if args == ["--launch"]:
        try:
            return launch_check()
        except Exception as e:                  # never in the way of the game
            print("update check: %s" % e, file=sys.stderr)
            return 0
    if args not in ([], ["--yes"]):
        print(__doc__)
        return 1
    try:
        have = current()
        tag, asset = newest(30)
        if not tag:
            say("No release with a Linux installer was found at %s" % PAGE)
            return 1
        if order(tag) <= (order(have) or ()):
            say("Vexx %s is the newest version." % have)
            return 0
        if not args and not ask("Vexx %s is out (you have %s). Install it?" % (tag, have)):
            return 0
        return install(tag, asset)
    except Exception as e:
        say("The update failed: %s\n\nReleases: %s" % (e, PAGE))
        return 1


if __name__ == "__main__":
    sys.exit(main())
