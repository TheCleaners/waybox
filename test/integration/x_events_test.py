#!/usr/bin/env python3
"""Integration test: an X11 window shows though its events were read early.

libxcb, writing to the X server, also reads what has come and keeps it in
memory. wlroots (0.19 to 0.20.3) looks there only when more comes from the
server: a window opened at that moment didn't show until some other X11
program did something. Two such moments:

- Xwayland's start, for the program it starts for: Waybox sets the root
  window's cursor as soon as it's ready.
- Later, on a changed cursor size: x_events_held.cpp holds that write back
  while a program opens a window and then does nothing more.

Skips (exit 77) without Xwayland or python3-xlib.

Usage: x_events_test.py <waybox-binary> <x_events_held library>
"""
import atexit
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import wbtest

SKIP = 77
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><cursor size="{size}"/></waybox>
</openbox_config>
"""


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    waybox, held_lib = sys.argv[1:]
    if shutil.which("Xwayland") is None:
        print("SKIP: Xwayland not found", file=sys.stderr)
        return SKIP
    try:
        import Xlib  # noqa: F401
    except ImportError:
        print("SKIP: python-xlib not installed", file=sys.stderr)
        return SKIP
    workdir = tempfile.mkdtemp(prefix="waybox-xevents-", dir="/tmp")
    atexit.register(shutil.rmtree, workdir, ignore_errors=True)
    run = os.path.join(workdir, "run")
    os.makedirs(run, 0o700)
    rc = os.path.join(workdir, "config", "waybox", "rc.xml")
    os.makedirs(os.path.dirname(rc))

    def write_rc(size):
        with open(rc, "w") as f:
            f.write(RC.format(size=size))
    write_rc(24)
    hold = os.path.join(workdir, "hold")
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(workdir, "config"), WB_RC_XML="", WB_MENU_XML="",
               WB_TEST_X_HOLD=hold)
    wenv = dict(env, LD_PRELOAD=env["LD_PRELOAD"] + ":" + os.path.abspath(held_lib))
    log_path = os.path.join(workdir, "waybox.log")
    with open(log_path, "w") as log:
        proc = subprocess.Popen([waybox, "--debug"], env=wenv, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def wait(pred, timeout=30.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def mapped():
        return len(re.findall(r"wb-geom mapped", text()))

    failures = []
    if not wait(lambda: "Successfully started server" in text() or proc.poll() is not None) or \
            proc.poll() is not None:
        print(f"FAIL: Waybox didn't start (status {proc.poll()})\n{text()[-2000:]}", file=sys.stderr)
        return 1
    display = re.search(r"Xwayland on DISPLAY=(:\d+)", text())
    if display is None:
        print("SKIP: no Xwayland in this Waybox", file=sys.stderr)
        return SKIP
    client = subprocess.Popen(
        [sys.executable, os.path.join(os.path.dirname(os.path.abspath(__file__)), "x11_client.py")],
        env=dict(env, DISPLAY=display[1]), stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    wbtest.reap_on_exit(client)
    try:
        client.stdin.write("window first 300 200 0000ff\n")
        client.stdin.flush()
        if not wait(lambda: mapped() == 1):
            raise RuntimeError("the window Xwayland started for never showed")
        time.sleep(1.0)  # (its events all handled: nothing more comes by itself)
        # A write held back, the second window's events come, then it goes on.
        open(hold, "w").close()
        write_rc(32)
        proc.send_signal(signal.SIGUSR2)
        if not wait(lambda: os.path.exists(hold + ".held")):
            raise RuntimeError("the changed cursor wrote nothing to X")
        client.stdin.write("window second 200 100 00ff00\n")
        client.stdin.flush()
        time.sleep(1.0)
        os.unlink(hold + ".held")
        if not wait(lambda: mapped() == 2, 10.0):
            failures.append("the second X11 window didn't show: its events stayed in memory")
    except RuntimeError as e:
        failures.append(str(e))
    finally:
        for path in (hold, hold + ".held"):
            if os.path.exists(path):
                os.unlink(path)
        client.kill()
        client.wait()
        proc.terminate()
        try:
            status = proc.wait(timeout=30)
        except subprocess.TimeoutExpired:
            status = "still running"
    if status != 0:
        failures.append(f"waybox's status {status}")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(text()[-3000:])
        return 1
    print("integration x events: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
