"""Shared by the integration tests.

Importing it gives the test a home folder of its own (HOME, with the XDG
state, data, cache and config folders at their places in it), removed when
the test ends: what a test's programs save never reaches the user's files.
Every test imports it.

reap_on_exit(proc): the Waybox (or other program) a test started goes when
the test does, however it ends: normally, on an exception the test doesn't
catch, or when meson stops it (SIGTERM on a timeout). Otherwise it would
keep running, orphaned, after a failed or timed-out test.

focus_waiter(log_path): call it before starting a program; what it returns
waits until Waybox's log says a window got the keyboard since then.

start_xvfb(args, **popen): an Xvfb on a display of its own (-displayfd):
(the process, ":N"), or (the process, None) if it didn't start.

image_data_dir(workdir): data folders with only what gdk-pixbuf needs to
read images (glycin's loaders, the MIME database), for a test that sets
XDG_DATA_DIRS to its own folders: append them, or every image is unreadable.
"""
import atexit
import json
import os
import shutil
import signal
import site
import subprocess
import sys
import tempfile
import time

# Run by hand inside a Waybox session too, a test's clients mustn't reach
# that session's Waybox: its socket and pid go (each test sets its own
# Waybox's where it needs them).
os.environ.pop("WAYBOX_SOCK", None)
os.environ.pop("WAYBOX_PID", None)
# Nor the session's D-Bus (a test's config errors would notify the user's
# desktop): tests that need a bus start a private one.
os.environ["DBUS_SESSION_BUS_ADDRESS"] = "disabled:"

_procs = []


def _on_sigterm(signum, frame):
    sys.exit(128 + signum)  # unwinds: finally blocks, then atexit


def _private_home():
    """HOME, a new folder. The XDG folders' variables go rather than being
    set: a session may export them (they'd win over HOME), and a test that
    sets a HOME of its own gets them in that one. A helper a test starts
    keeps the test's."""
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


_private_home()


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


def start_xvfb(args, **popen):
    """Xvfb with `args`, on the display it picks (-displayfd). The number
    is read up to its newline before the pipe closes: Xvfb writes the two
    separately, and a newline written into a closed pipe is fatal to it
    ("Cannot write display number"), after which another test's X server
    can take the display this test then connects to."""
    rfd, wfd = os.pipe()
    proc = subprocess.Popen(["Xvfb", "-displayfd", str(wfd)] + list(args), pass_fds=[wfd],
                            **popen)
    os.close(wfd)
    said = b""
    try:
        while not said.endswith(b"\n"):
            chunk = os.read(rfd, 64)
            if not chunk:
                break  # (it ended without saying)
            said += chunk
    finally:
        os.close(rfd)
    num = said.decode(errors="replace").strip()
    return proc, (f":{num}" if said.endswith(b"\n") and num.isdigit() else None)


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
