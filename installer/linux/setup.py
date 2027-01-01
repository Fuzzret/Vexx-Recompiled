#!/usr/bin/env python3
"""The Linux installer's program: ask for the disc image, build the game with
recompile.py, and put the launcher, updater and menu entry in place.

Runs from the unpacked payload on the bundled Python (see header.sh).
"""
import argparse
import ctypes
import os
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
APP = "vexx-recompiled"
TITLE = "Vexx - Recompiled"
NEEDED_LIBS = ("libSDL2-2.0.so.0", "libGLESv2.so.2")


def home_dir(variable, default):
    return os.environ.get(variable) or os.path.join(os.path.expanduser("~"), default)


DATA = home_dir("XDG_DATA_HOME", ".local/share")
CACHE = home_dir("XDG_CACHE_HOME", ".cache")


class Problem(Exception):
    pass


class Cancelled(Exception):
    pass


# ---- talking to the player -------------------------------------------------

def typed_path(s):
    """What was typed or dragged in. A terminal pastes a dragged file quoted or
    escaped as the shell would want it."""
    s = s.strip()
    if s and not os.path.exists(os.path.expanduser(s)):
        try:
            words = shlex.split(s)
        except ValueError:                      # a lone apostrophe in the name
            words = []
        if len(words) == 1:
            s = words[0]
    return os.path.expanduser(s)


class UI:
    """A terminal when there is one; desktop dialogs when there is a desktop
    and no terminal, or no way to ask in it."""

    def __init__(self, silent):
        self.silent = silent
        self.tty = not silent and sys.stdin.isatty() and sys.stdout.isatty()
        desktop = not silent and (os.environ.get("DISPLAY") or os.environ.get("WAYLAND_DISPLAY"))
        self.zenity = desktop and shutil.which("zenity")
        self.kdialog = desktop and not self.zenity and shutil.which("kdialog")
        self.bar = None
        self.qdbus = None
        self.last = ""

    def _dialog(self, args):
        return subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)

    def ask_image(self):
        start = os.path.expanduser("~")
        if self.zenity:
            p = self._dialog([self.zenity, "--file-selection", "--title=Choose your Vexx disc image",
                              "--file-filter=Disc images | *.iso *.ISO *.xiso *.XISO",
                              "--file-filter=All files | *"])
            if p.returncode:
                raise Cancelled
            return p.stdout.rstrip("\n")
        if self.kdialog:
            p = self._dialog([self.kdialog, "--title", "Choose your Vexx disc image",
                              "--getopenfilename", start, "Disc images (*.iso *.ISO *.xiso)"])
            if p.returncode:
                raise Cancelled
            return p.stdout.rstrip("\n")
        if self.tty:
            print("Your own Vexx Xbox disc image (.iso) is needed. You can drag the file here.")
            try:
                s = typed_path(input("Disc image: "))
            except EOFError:
                raise Cancelled
            if not s:
                raise Cancelled
            return s
        raise Problem("Say which disc image to use:  sh VexxSetup-Linux.run /path/to/vexx.iso")

    def progress(self, percent, text):
        percent = int(percent)
        if self.zenity:
            if self.bar is None:
                self.bar = subprocess.Popen(
                    [self.zenity, "--progress", "--title=" + TITLE, "--text=Installing", "--percentage=0",
                     "--auto-close", "--width=460"], stdin=subprocess.PIPE, text=True,
                    stderr=subprocess.DEVNULL)
            try:
                self.bar.stdin.write("# %s\n%d\n" % (text, min(percent, 99)))
                self.bar.stdin.flush()
            except OSError:
                pass
            if self.bar.poll() not in (None, 0):
                raise Cancelled
        elif self.kdialog:
            self.qdbus = self.qdbus or shutil.which("qdbus6") or shutil.which("qdbus")
            if self.bar is None and self.qdbus:
                p = self._dialog([self.kdialog, "--title", TITLE, "--progressbar", text, "100"])
                self.bar = p.stdout.split() if p.returncode == 0 else []
            if self.bar:
                self._dialog([self.qdbus] + self.bar + ["Set", "", "value", str(percent)])
                self._dialog([self.qdbus] + self.bar + ["setLabelText", text])
        if self.tty:
            done = percent * 30 // 100
            sys.stdout.write("\r[%s%s] %3d%%  %-58s" % ("#" * done, "." * (30 - done), percent, text[:58]))
            sys.stdout.flush()
        elif text != self.last and not (self.zenity or self.kdialog):
            print("%3d%% %s" % (percent, text), flush=True)
        self.last = text

    def close_progress(self):
        if self.zenity and self.bar:
            try:
                self.bar.stdin.close()
            except OSError:
                pass
            if self.bar.poll() is None:
                self.bar.terminate()
        elif self.kdialog and self.bar:
            self._dialog([self.qdbus] + self.bar + ["close"])
        self.bar = None
        if self.tty:
            print()

    def message(self, text, error=False):
        print(text, file=sys.stderr if error else sys.stdout, flush=True)
        if self.zenity:
            self._dialog([self.zenity, "--error" if error else "--info", "--no-markup",
                          "--title=" + TITLE, "--width=460", "--text=" + text])
        elif self.kdialog:
            self._dialog([self.kdialog, "--title", TITLE, "--error" if error else "--msgbox", text])


# ---- checks ----------------------------------------------------------------

def missing_libraries():
    out = []
    for name in NEEDED_LIBS:
        try:
            ctypes.CDLL(name)
        except OSError:
            out.append(name)
    return out


def install_command():
    """The command that installs SDL2 and OpenGL ES on this distribution."""
    ids = []
    try:
        with open("/etc/os-release", encoding="utf-8") as fh:
            for line in fh:
                key, _, value = line.strip().partition("=")
                if key in ("ID", "ID_LIKE"):
                    ids += value.strip('"').split()
    except OSError:
        pass
    for names, command in (
            (("debian", "ubuntu"), "sudo apt install libsdl2-2.0-0 libgles2"),
            (("fedora", "rhel"), "sudo dnf install SDL2 libglvnd-gles"),
            (("arch",), "sudo pacman -S sdl2-compat libglvnd"),
            (("suse", "opensuse"), "sudo zypper install libSDL2-2_0-0 libglvnd")):
        if any(i in names for i in ids):
            return command
    return "install SDL2 and the OpenGL ES library (libGLESv2) with your package manager"


def free_gb(path):
    while not os.path.exists(path):
        path = os.path.dirname(path)
    st = os.statvfs(path)
    return st.f_bavail * st.f_frsize / 1e9


def installed(dest):
    return (os.path.isfile(os.path.join(dest, "VERSION"))
            and os.path.isfile(os.path.join(dest, "Vexx", "default.xbe")))


# ---- the files around the game ---------------------------------------------

def write(path, text, mode=0o644):
    """All or nothing, and a new file rather than new content in the old one: a
    launcher that is running (the updater starts from it) reads on in the old."""
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path + ".part", "w", encoding="utf-8", newline="\n") as fh:
        fh.write(text)
    os.chmod(path + ".part", mode)
    os.replace(path + ".part", path)


LAUNCHER = """#!/bin/sh
# Starts Vexx - Recompiled. Written by the installer, and again by each update.
here=$(dirname "$(readlink -f "$0")")
# Looks for a newer version once a day and asks. Off: updates=off in updater.conf.
if command -v python3 >/dev/null 2>&1; then
    python3 -I "$here/updater.py" --launch || true
fi
export VEXX_GAME_DIR="$here/Vexx" VEXX_CONFIG_DIR="$here"
export RECOMP_SAVE_DIR="$here/saves" VEXX_SYSTEM_DIR="$here/system"
# So the desktop knows the window belongs to the menu entry, and the volume
# mixer calls it by its name.
export SDL_VIDEO_X11_WMCLASS=vexx-recompiled SDL_VIDEO_WAYLAND_WMCLASS=vexx-recompiled
export SDL_AUDIO_DEVICE_APP_NAME=Vexx SDL_APP_NAME=Vexx
cd "$here" && exec ./vexx-game "$@"
"""

UNINSTALLER = """#!/bin/sh
# Removes the program and the copy of the disc. Saved games and settings stay.
here=$(dirname "$(readlink -f "$0")")
[ -f "$here/vexx-game" ] || { echo "Vexx is not installed in $here"; exit 1; }
rm -rf "$here/Vexx" "$here/system" "$here/licenses" "$here/update"
rm -f "$here/vexx-game" "$here/vexx.sh" "$here/updater.py" "$here/VERSION" "$here/icon.svg" \\
      "$here/vexx_log.txt" "$here/vexx_log_previous.txt" "$here/xbox_kernel.log" \\
      "$here/vexx_shaders.bin" "$here/.last-update-check"
entry=${XDG_DATA_HOME:-$HOME/.local/share}/applications/vexx-recompiled.desktop
grep -qsxF "Icon=$here/icon.svg" "$entry" && rm -f "$entry"
rm -f "$here/uninstall.sh"
echo "Removed. Your saved games and settings are still in $here"
"""

UPDATER_CONF = """# Looking for a newer version when the game starts, at most once a day:
#   updates=ask   say so and ask before installing (the default)
#   updates=off   never look
updates=ask
"""

SETTINGS = """; See docs: quality speed, balanced or quality; resolution_scale 1 to 4.
quality=balanced
resolution_scale=2
"""

# Our own mark: the game's art is not ours to ship.
ICON = """<svg xmlns="http://www.w3.org/2000/svg" width="128" height="128" viewBox="0 0 128 128">
<rect width="128" height="128" rx="24" fill="#16213e"/>
<path d="M22 28h24l18 48 18-48h24L76 104H52z" fill="#f2c14e"/>
</svg>
"""


def exec_quote(path):
    """A path in the Exec line of a desktop entry."""
    out = "".join("\\" + c if c in '"`$\\' else c for c in path)
    return '"%s"' % out.replace("\\", "\\\\").replace("%", "%%")


def has_menu_entry(dest):
    try:
        with open(os.path.join(DATA, "applications", APP + ".desktop"), encoding="utf-8") as fh:
            # The Icon line holds the folder as it is; Exec's is escaped.
            return "Icon=%s\n" % os.path.join(dest, "icon.svg") in fh.read()
    except OSError:
        return False


def finish(dest, shortcuts):
    write(os.path.join(dest, "vexx.sh"), LAUNCHER, 0o755)
    write(os.path.join(dest, "uninstall.sh"), UNINSTALLER, 0o755)
    for name in ("updater.py", "VERSION"):
        with open(os.path.join(HERE, name), encoding="utf-8") as fh:
            write(os.path.join(dest, name), fh.read())
    lic = os.path.join(HERE, "licenses")
    for name in os.listdir(lic):
        os.makedirs(os.path.join(dest, "licenses"), exist_ok=True)
        shutil.copyfile(os.path.join(lic, name), os.path.join(dest, "licenses", name))
    for name, text in (("updater.conf", UPDATER_CONF), ("vexx_settings.ini", SETTINGS)):
        if not os.path.exists(os.path.join(dest, name)):
            write(os.path.join(dest, name), text)
    write(os.path.join(dest, "icon.svg"), ICON)
    os.makedirs(os.path.join(dest, "saves"), exist_ok=True)
    if shortcuts:
        apps = os.path.join(DATA, "applications")
        launcher = os.path.join(dest, "vexx.sh")
        # GLib looks for the program before it turns %% back into %.
        command = ("/bin/sh " if "%" in launcher else "") + exec_quote(launcher)
        write(os.path.join(apps, APP + ".desktop"),
              "[Desktop Entry]\nType=Application\nName=Vexx\nComment=Vexx - Recompiled\n"
              "Exec=%s\nIcon=%s\nTerminal=false\nCategories=Game;\nStartupWMClass=%s\n"
              % (command, os.path.join(dest, "icon.svg"), APP), 0o755)
        if shutil.which("update-desktop-database"):
            subprocess.run(["update-desktop-database", "-q", apps], stderr=subprocess.DEVNULL)


# ---- building --------------------------------------------------------------

def build(ui, args, log):
    env = {k: v for k, v in os.environ.items() if not k.startswith(("PYTHON", "ZIG_"))}
    env["ZIG_LOCAL_CACHE_DIR"] = env["ZIG_GLOBAL_CACHE_DIR"] = os.path.join(HERE, "zig-cache")
    env["TMPDIR"] = HERE
    p = subprocess.Popen([sys.executable, "-X", "utf8", os.path.join(HERE, "recompile.py")] + args,
                         cwd=HERE, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                         text=True, errors="replace", start_new_session=True)
    error = None
    try:
        for line in p.stdout:
            log.write(line)
            log.flush()
            if line.startswith("@@P "):
                pct, _, text = line[4:].strip().partition(" ")
                ui.progress(float(pct), text)
            elif line.startswith("@@E "):
                error = line[4:].strip().replace("\\n", "\n")
        p.wait()
    finally:
        # Cancelled or interrupted: the compilers go with it.
        if p.poll() is None:
            os.killpg(p.pid, signal.SIGKILL)
            p.wait()
        ui.close_progress()
    if p.returncode:
        raise Problem(error or "Building the game failed.")


def interrupted(signum, frame):
    raise KeyboardInterrupt


def main():
    # The terminal closed, or asked to stop: as Ctrl+C, so the compilers stop too.
    for s in (signal.SIGTERM, signal.SIGHUP):
        signal.signal(s, interrupted)
    ap = argparse.ArgumentParser(prog="VexxSetup-Linux.run", description="Installs Vexx - Recompiled from your "
                                 "own Vexx Xbox disc image.")
    ap.add_argument("image", nargs="?", help="the .iso; asked for when not given")
    ap.add_argument("--dir", default=os.path.join(DATA, APP), help="install here (default: %(default)s)")
    ap.add_argument("--update", action="store_true",
                    help="rebuild an installed copy from its game files; no disc image needed")
    ap.add_argument("--no-shortcuts", action="store_true", help="no entry in the applications menu")
    ap.add_argument("--silent", action="store_true", help="no questions and no windows")
    ap.add_argument("--from-updater", action="store_true", help=argparse.SUPPRESS)
    opts = ap.parse_args()
    dest = os.path.abspath(os.path.expanduser(opts.dir))
    with open(os.path.join(HERE, "VERSION"), encoding="utf-8") as fh:
        version = fh.read().strip()
    ui = UI(opts.silent)
    log_path = os.path.join(CACHE, APP + "-setup.log")
    print("%s %s" % (TITLE, version), flush=True)
    logged = False

    existing = installed(dest)
    # Run again over an installed copy with no image: an update.
    update = opts.update or (existing and not opts.image)
    try:
        lost = missing_libraries()
        if lost:
            raise Problem("Two libraries the game needs are not both here (missing: %s).\n\n"
                          "Install them, then run this installer again:\n    %s"
                          % (", ".join(lost), install_command()))
        if update and not existing:
            raise Problem("There is no installed copy in %s to update." % dest)
        if os.path.isdir(dest) and os.listdir(dest) and not existing:
            # Ours, if an earlier attempt or an uninstall left saves behind.
            if not set(os.listdir(dest)) <= {"saves", "Vexx", "updater.conf", "vexx_settings.ini",
                                             "vexx_log.txt", "vexx_log_previous.txt"}:
                raise Problem("%s already has other files in it. Choose an empty folder with --dir." % dest)
        need = 1.0 if update else 3.5
        if free_gb(dest) < need:
            raise Problem("Not enough free space in %s: %.1f GB are needed." % (dest, need))
        # HERE is in the cache folder, often on the same drive but not always.
        if free_gb(HERE) < 1.0:
            raise Problem("Not enough free space in %s: the build needs 1 GB there while it runs.\n\n"
                          "Point XDG_CACHE_HOME at a folder with more room and run the installer again."
                          % os.path.dirname(HERE))
        image = None
        if not update:
            image = os.path.abspath(opts.image or ui.ask_image())
            if not os.path.isfile(image):
                raise Problem("There is no file %s" % image)
        print("%s %s" % ("Updating" if update else "Installing into", dest))

        created = not os.path.exists(dest)
        os.makedirs(CACHE, exist_ok=True)
        os.makedirs(dest, exist_ok=True)
        try:
            with open(log_path, "w", encoding="utf-8") as log:
                logged = True
                log.write("%s %s %s\n" % (TITLE, version, " ".join(sys.argv[1:])))
                build(ui, ["--update", dest] if update else [image, dest], log)
        except BaseException:
            # A first install that did not finish leaves nothing.
            if created:
                shutil.rmtree(dest, ignore_errors=True)
            raise
        # An update leaves the menu as the player has it.
        finish(dest, has_menu_entry(dest) if update else not opts.no_shortcuts)
    except Cancelled:
        print("Cancelled.")
        return 1
    except KeyboardInterrupt:
        print("\nCancelled.")
        return 130
    except Problem as e:
        detail = "\n\nDetails are in %s" % log_path if logged else ""
        ui.message(str(e) + detail, error=True)
        return 2
    except OSError as e:
        ui.message("The installation failed: %s" % e, error=True)
        return 3
    if opts.from_updater:
        print("Updated to %s." % version)
        return 0
    how = "Start it from your applications menu (Vexx), or run" if has_menu_entry(dest) else "Start it with"
    ui.message("Vexx %s is %s.\n\n%s:\n    %s\n\nHold Back+Start on a controller for a second to quit. "
               "Click both sticks together, or press F10, for settings." % (version, "updated" if update else "installed", how,
                                            os.path.join(dest, "vexx.sh")))
    return 0


if __name__ == "__main__":
    sys.exit(main())
