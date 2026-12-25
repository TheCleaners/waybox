#!/usr/bin/env python3
"""Integration test of the tests themselves: none of their X servers takes a
display a session may use.

X displays are machine-wide, and a session's DISPLAY (:0) stays set for the
user's services after its compositor ends: a test's Waybox there gets the
windows of the user's programs, and the test types into them.

1. A Waybox started as every test starts one reserves a display from :10 up,
   and holds no lower one's lock file.
2. start_xvfb's is from :40 up, and answers. One killed leaves its display
   to the next; one ended with stop_xvfb leaves no file.
3. Every integration test gets both from wbtest: each imports it (or
   wbconf_rig or wbrig, which do), and none
   starts an X server itself.

Usage: x_display_test.py <waybox-binary>
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
FIRST = 10


def locks_of(pid):
    """The displays whose lock file names `pid`."""
    found = []
    for path in glob.glob("/tmp/.X*-lock"):
        try:
            with open(path) as f:
                # (wlroots writes the terminating NUL too)
                if f.read().strip(" \n\0") == str(pid):
                    found.append(int(re.search(r"\.X(\d+)-lock", path)[1]))
        except (OSError, TypeError):
            pass  # (gone since, or not a display's)
    return found


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    failures = []

    # 3. Every test goes through wbtest.
    here = os.path.dirname(os.path.abspath(__file__))
    for path in sorted(glob.glob(os.path.join(here, "*_test.py"))):
        with open(path) as f:
            text = f.read()
        name = os.path.basename(path)
        if not re.search(r"^(import|from) (wbtest|wbconf_rig|wbrig)\b", text, re.M):
            failures.append(f"{name} doesn't import wbtest")
        if re.search(r"""\[\s*["'](Xvfb|Xwayland|Xephyr|Xorg|xvfb-run)["']""", text):
            failures.append(f"{name} starts an X server itself, not with wbtest.start_xvfb")

    # 1. Waybox's own.
    workdir = tempfile.mkdtemp(prefix="waybox-xdisplay-", dir="/tmp")
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    # (WLR_XWAYLAND: the display is reserved without an Xwayland installed,
    # and nothing here starts it)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=runtime,
               XDG_CONFIG_HOME=os.path.join(workdir, "config"), WB_RC_XML="", WB_MENU_XML="",
               WLR_XWAYLAND="/bin/false")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    skipped = None
    with open(log_path, "w") as log:
        proc = subprocess.Popen([sys.argv[1], "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    end = time.monotonic() + 30
    while proc.poll() is None and time.monotonic() < end and "started server" not in text():
        time.sleep(0.05)
    said = re.search(r"Xwayland on DISPLAY=:(\d+)", text())
    if proc.poll() is not None or "started server" not in text():
        failures.append(f"Waybox didn't start (status {proc.poll()})")
    elif said is None:
        # Built without Xwayland, or every display from FIRST up is taken.
        skipped = "Waybox reserved no X display"
    else:
        held = locks_of(proc.pid)
        if int(said[1]) not in held:
            failures.append(f"Waybox on :{said[1]}, but the locks naming it are {held}")
        if min(held + [int(said[1])]) < FIRST:
            failures.append(f"a test's Waybox took a session's display (:{said[1]}; locks {held})")
    if proc.poll() is None:
        proc.terminate()
        proc.wait(timeout=20)

    # 2. The Xvfb the tests start.
    if shutil.which("Xvfb") is not None:
        xvfb, display = wbtest.start_xvfb(["-screen", "0", "64x64x24", "-nolisten", "tcp"],
                                          stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wbtest.reap_on_exit(xvfb)
        if int(display[1:]) < 40 or locks_of(xvfb.pid) != [int(display[1:])]:
            failures.append(f"start_xvfb's is on {display}, its locks {locks_of(xvfb.pid)}")
        n = int(display[1:])
        if not wbtest._x_display_held(n):
            failures.append(f"{display} is an Xvfb's, but counts as free")
        xvfb.kill()
        xvfb.wait()
        if locks_of(xvfb.pid) and wbtest._x_display_held(n):
            failures.append(f"{display}, left by one killed, counts as taken")
        after, display = wbtest.start_xvfb(["-screen", "0", "64x64x24", "-nolisten", "tcp"],
                                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        wbtest.reap_on_exit(after)
        if int(display[1:]) > n and not wbtest._x_display_held(n):
            failures.append(f"the display of one killed (:{n}) was passed over for {display}")
        wbtest.stop_xvfb(after)
        if locks_of(after.pid):
            failures.append(f"stop_xvfb left {display}'s lock file")

    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(text()[-3000:])
        return 1
    shutil.rmtree(workdir, ignore_errors=True)
    if skipped:
        print(f"SKIP: {skipped}", file=sys.stderr)
        return SKIP
    print("integration x display: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
