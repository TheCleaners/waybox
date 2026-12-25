"""Shared by the integration tests.

Importing it gives the test a home folder of its own (HOME, with the XDG
state, data, cache and config folders at their places in it), removed when
the test ends: what a test's programs save never reaches the user's files.
Every test imports it.

reap_on_exit(proc): the Waybox (or other program) a test started goes when
the test does, however it ends: normally, on an exception the test doesn't
catch, or when meson stops it (SIGTERM on a timeout). Otherwise it would
keep running, orphaned, after a failed or timed-out test.

A sanitizer's report from any program a test starts fails the test.

focus_waiter(log_path): call it before starting a program; what it returns
waits until Waybox's log says a window got the keyboard since then.

Nor does a test's X server take a display a session may use: Waybox's
Xwayland gets one from :10 up (test_preload.cpp, preloaded into what the
test starts), start_xvfb's from :40 up.

start_xvfb(args, **popen): an Xvfb on a display of its own: (the process,
":N"). It raises if none starts. stop_xvfb(proc): ends it, its files gone.

image_data_dir(workdir): data folders with only what gdk-pixbuf needs to
read images (glycin's loaders, the MIME database), for a test that sets
XDG_DATA_DIRS to its own folders: append them, or every image is unreadable.
"""
import atexit
import json
import os
import re
import shutil
import signal
import site
import socket
import subprocess
import sys
import tempfile
import time

# Run by hand inside a Waybox session too, a test's clients mustn't reach
# that session's Waybox: its socket and pid go (each test sets its own
# Waybox's where it needs them).
os.environ.pop("WAYBOX_SOCK", None)
os.environ.pop("WAYBOX_PID", None)
# Nor its displays: a program started without its test's own would open there.
os.environ.pop("DISPLAY", None)
os.environ.pop("WAYLAND_DISPLAY", None)
# Nor the session's D-Bus (a test's config errors would notify the user's
# desktop): tests that need a bus start a private one.
os.environ["DBUS_SESSION_BUS_ADDRESS"] = "disabled:"
# Nor an installed Agent UI window: a test that wants one names it.
os.environ["WAYBOX_AGENT_UI"] = ""
# Nor gvfs, which GIO loads where it's installed (services on the test's bus).
os.environ["GIO_USE_VFS"] = "local"

_procs = []


def _on_sigterm(signum, frame):
    sys.exit(128 + signum)  # unwinds: finally blocks, then atexit


def _sanitizer_reports():
    """A sanitizer's report from any program of this test fails it, whatever
    the test made of that program's output and exit status: test_preload.cpp
    has them written to a folder, looked at last, once all of them ended."""
    if "WB_TEST_REPORTS" in os.environ:
        return  # (a helper of a test's: the test looks)
    folder = os.environ["WB_TEST_REPORTS"] = tempfile.mkdtemp(prefix="wbtest-reports-")
    pid = os.getpid()

    def look():
        if os.getpid() != pid:
            return
        end = time.monotonic() + 10
        for name in os.listdir(folder):  # (looking for leaks takes a moment)
            if name.startswith("runs."):
                while time.monotonic() < end and _runs(int(name[5:])):
                    time.sleep(0.05)
        bad = []
        for name in sorted(os.listdir(folder)):
            with open(os.path.join(folder, name), errors="replace") as f:
                text = f.read()
            # (not the list of suppressions used, which goes there too)
            if re.search(r"(ERROR|WARNING): \w+Sanitizer|runtime error: ", text):
                bad.append(text)
        shutil.rmtree(folder, ignore_errors=True)
        if bad:
            sys.stdout.flush()
            for text in bad[:5]:
                print(text[:6000], file=sys.stderr)
            print(f"FAIL: {len(bad)} sanitizer report(s) from what the test started", file=sys.stderr)
            sys.stderr.flush()
            os._exit(1)  # (the exit status is settled by now otherwise)
    atexit.register(look)


def _runs(pid):
    """Whether a process is there, and not a zombie."""
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(") ", 1)[1][0] not in "ZX"
    except (OSError, IndexError):
        pass
    if os.path.exists("/proc/self/stat"):
        return False
    r = subprocess.run(["ps", "-o", "stat=", "-p", str(pid)], capture_output=True, text=True)
    return r.stdout.strip()[:1] not in ("", "Z")


# First: what's registered first runs last at exit.
_sanitizer_reports()


def _private_home():
    """HOME, a new folder, and an XDG_RUNTIME_DIR in it. The other XDG
    folders' variables go rather than being set: a session may export them
    (they'd win over HOME), and a test that sets a HOME of its own gets them
    in that one. A helper a test starts keeps the test's."""
    if "WB_TEST_HOME" in os.environ:
        return
    home = tempfile.mkdtemp(prefix="wbtest-home-")
    pid = os.getpid()
    atexit.register(lambda: os.getpid() == pid and shutil.rmtree(home, ignore_errors=True))
    if signal.getsignal(signal.SIGTERM) in (signal.SIG_DFL, None):
        signal.signal(signal.SIGTERM, _on_sigterm)
    # (Python packages installed for the user are still found)
    os.environ.setdefault("PYTHONUSERBASE", site.getuserbase())
    os.environ["HOME"] = os.environ["WB_TEST_HOME"] = home
    for name in ("STATE", "DATA", "CACHE", "CONFIG"):
        os.environ.pop(f"XDG_{name}_HOME", None)
    # (never the session's: a bus, dconf, a portal or gvfs started without
    # one of the test's would put its sockets and mounts there)
    run = os.environ["XDG_RUNTIME_DIR"] = os.path.join(home, "run")
    os.mkdir(run, 0o700)


_private_home()


def _preload():
    """Preloads test_preload.cpp's library into what this test starts. Meson
    names it; run by hand, it's in the build of a program given. No test
    runs without: its Waybox could take the :0 of the user's session, and
    get the windows of the programs that still go there."""
    name = "libwb_test_preload.so"
    lib = os.environ.get("WB_TEST_PRELOAD", "")
    for arg in sys.argv[1:]:
        folder = os.path.dirname(os.path.abspath(arg))
        while not os.path.isfile(lib) and folder != "/":
            lib = os.path.join(folder, "test", name)
            folder = os.path.dirname(folder)
    if not os.path.isfile(lib):
        sys.exit(f"FAIL: {name} not found: run this through `meson test`, or set "
                 "WB_TEST_PRELOAD to the one in a build's test folder")
    os.environ["WB_TEST_PRELOAD"] = lib
    others = [x for x in os.environ.get("LD_PRELOAD", "").split(":") if x and x != lib]
    os.environ["LD_PRELOAD"] = ":".join([lib] + others)


_preload()


def _reap():
    for proc in _procs:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()


def reap_on_exit(proc):
    if not _procs:
        atexit.register(_reap)
    _procs.append(proc)
    return proc


def kept_by_wbconf(path, text, home=None):
    """Whether wbconf's history (in this test's HOME, or `home`) has `path` as `text`,
    and there's no FILE.bak beside it."""
    folder = os.path.join(home or os.environ["HOME"], ".local", "state", "wbconf", "history")
    found = False
    for name in os.listdir(folder) if os.path.isdir(folder) else []:
        with open(os.path.join(folder, name)) as f:
            found = found or any(i.get("target") == path and
                                 (i.get("before") or {}).get("text") == text
                                 for i in json.load(f).get("items", []))
    return found and not os.path.exists(path + ".bak")


def focus_waiter(log_path, timeout=30.0):
    """wbconf's window takes seconds to come on a loaded machine (more when
    sanitized): keys sent before go nowhere. True once a window has the
    keyboard; False if none did, or the program (`app`) ended."""
    def times():
        with open(log_path, errors="replace") as f:
            return f.read().count("Keyboard focus is now on surface")
    before = times()

    def wait(app=None):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if times() > before:
                time.sleep(0.3)  # (its first frame drawn, its idle work done)
                return True
            if app is not None and app.poll() is not None:
                return False
            time.sleep(0.05)
        return False
    return wait


_BUS_CONFIG = """<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:dir={dir}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""


def _x_display_held(n):
    """Whether display `n`'s lock file names a process that's there. One
    killed leaves its lock file and socket: an Xvfb replaces those."""
    try:
        with open(f"/tmp/.X{n}-lock") as f:
            os.kill(int(f.read().strip(" \n\0")), 0)
        return True
    except PermissionError:
        return True  # (another user's)
    except (OSError, ValueError, OverflowError):
        return False


def start_xvfb(args, **popen):
    """Xvfb with `args`, on the first display free from :40 up: above those
    wlroots tries, and never a session's (Xvfb's own -displayfd starts at :0,
    and takes no lock file). Ready when the display's lock file names it and
    its socket answers; it ends by itself when the display is another's."""
    for n in range(40, 99):
        if _x_display_held(n):
            continue
        proc = subprocess.Popen(["Xvfb", f":{n}"] + list(args), **popen)
        end = time.monotonic() + 30
        while proc.poll() is None and time.monotonic() < end:
            try:
                with open(f"/tmp/.X{n}-lock") as f:
                    ours = f.read().strip() == str(proc.pid)
                with socket.socket(socket.AF_UNIX) as s:
                    s.connect(f"/tmp/.X11-unix/X{n}")
                if ours:
                    return proc, f":{n}"
            except OSError:
                pass  # (not there yet)
            time.sleep(0.05)
        if proc.poll() is None:
            stop_xvfb(proc)
            raise RuntimeError(f"Xvfb on :{n} doesn't answer")
    raise RuntimeError("Xvfb started on no display from :40 to :98")


def stop_xvfb(proc):
    """Asked to end, so it takes its lock file and socket away with it."""
    proc.terminate()
    try:
        proc.wait(timeout=10)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()


def private_bus(workdir):
    """A session bus of the test's own, reaped at exit: (process, address).
    It activates nothing (no service folders: the system's portals, gvfs
    and the rest never start), and its socket is in the test's folder, so
    nothing it does reaches the user's runtime folder."""
    folder = os.path.join(workdir, "bus")
    os.makedirs(folder, 0o700, exist_ok=True)
    config = os.path.join(folder, "session.conf")
    with open(config, "w") as f:
        f.write(_BUS_CONFIG.format(dir=folder))
    env = dict(os.environ, XDG_RUNTIME_DIR=folder)
    proc = reap_on_exit(subprocess.Popen(
        ["dbus-daemon", "--config-file=" + config, "--nofork", "--print-address"],
        stdout=subprocess.PIPE, text=True, env=env))
    address = proc.stdout.readline().strip()
    if not address:
        raise RuntimeError("dbus-daemon didn't start")
    return proc, address


def image_data_dir(workdir):
    """Folders for XDG_DATA_DIRS (colon-separated) with only the system's
    glycin-loaders and mime, each system data folder's own, in its order:
    gdk-pixbuf 2.44 reads images through glycin, which finds its loaders
    and the MIME database there, merged across the folders (one alone,
    flatpak's exported mime for one, has only a few types)."""
    system = (os.environ.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share").split(":")
    out = []
    for n, d in enumerate(dict.fromkeys(x for x in system + ["/usr/share"] if x)):
        found = [name for name in ("glycin-loaders", "mime") if os.path.isdir(os.path.join(d, name))]
        if not found:
            continue
        mine = os.path.join(workdir, f"image-data-{n}")
        os.makedirs(mine, exist_ok=True)
        for name in found:
            if not os.path.lexists(os.path.join(mine, name)):
                os.symlink(os.path.join(d, name), os.path.join(mine, name))
        out.append(mine)
    return ":".join(out)
