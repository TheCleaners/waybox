#!/usr/bin/env python3
"""Integration test: capture sessions held across a lock, a window's unmap
and remap, and a GPU reset.

A recorder (capture_session_client) holds one ext-image-copy-capture
session of the monitor, and another one of a window (its own capture
source, as when sharing a window), always with a frame asked for, as
recorders do. Then:

1. The window unmaps itself (a null buffer) and maps again: its session
   goes on. While it's unmapped, nothing of it is captured; mapped again,
   it is, in the same session.
2. The screen is locked: the window's session is stopped (its scene isn't
   under the lock screen), and a new one is refused (stopped at once, the
   recorder still connected); the monitor's session
   goes on and shows only the lock screen. The locker exits without
   unlocking: the monitor's session shows the blank screen, still nothing
   of the window. A new locker unlocks: the monitor's session shows the
   window again, the same session throughout, and a new window session
   captures it.
3. A GPU reset (WAYBOX_TEST_GPU_RESET=1, over IPC): the window's session
   is stopped (its source was made with the old renderer), and a new one
   captures the window. The monitor's session goes on, its frames now
   copied with the new renderer: the window unmapped and mapped again
   shows in them.
4. Waybox exits cleanly, no sanitizer report.

Skips (exit 77) without a headless display, or wlroots 0.20 (which window
capture needs).

Usage: capture_session_test.py <waybox> <capture_session_client>
       <session_client> <lock_client>
"""
import json
import os
import queue
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
WINDOW = (64, 112, 160)   # session_client's 0xff4070a0
GREEN = (0, 255, 0)       # lock_client
BLANK = (20, 20, 20)      # session_lock.cpp kBlank, the locker gone


class Client:
    """A test client answering commands on stdin with lines, then "ok"."""

    def __init__(self, argv, env):
        self.proc = wbtest.reap_on_exit(subprocess.Popen(
            argv, env=env, text=True, stdin=subprocess.PIPE, stdout=subprocess.PIPE))
        self.lines = queue.Queue()
        self.said = []   # lines said between commands ("stopped", ...)
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line.strip())

    def wait_for(self, want, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                line = self.lines.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            if line == want:
                return True
            self.said.append(line)
        return False

    def cmd(self, line, timeout=10.0):
        """The lines it answers `line` with (before its "ok")."""
        self.proc.stdin.write(line + "\n")
        self.proc.stdin.flush()
        out = []
        end = time.time() + timeout
        while time.time() < end:
            try:
                got = self.lines.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            if got == "ok":
                return out
            if got in ("stopped",) or got.startswith("constraints"):
                self.said.append(got)
            else:
                out.append(got)
        raise RuntimeError(f"{self.proc.args[1:]}: {line!r} went unanswered: {out} "
                           f"(exit status {self.proc.poll()})")

    def heard(self, what):
        """Whether it said `what` since last asked (and forget what it said)."""
        while True:
            try:
                self.said.append(self.lines.get_nowait())
            except queue.Empty:
                break
        found = what in self.said
        self.said = []
        return found


def color(line):
    """(r, g, b) of a "frame R G B" line, else the line."""
    parts = line.split()
    if len(parts) == 4 and parts[0] == "frame":
        return tuple(int(p) for p in parts[1:])
    return line


def ipc(runtime, display, request):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(5)
        c.connect(os.path.join(runtime, f"waybox-{display}.sock"))
        c.sendall((json.dumps(request) + "\n").encode())
        buf = b""
        while not buf.endswith(b"\n"):
            chunk = c.recv(65536)
            if not chunk:
                break
            buf += chunk
    return json.loads(buf)


def main():
    if len(sys.argv) != 5:
        print(__doc__)
        sys.exit(2)
    waybox, capture_bin, window_bin, lock_bin = sys.argv[1:]
    workdir = tempfile.mkdtemp(prefix="waybox-capsession-", dir="/tmp")
    try:
        return run(workdir, waybox, capture_bin, window_bin, lock_bin)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run(workdir, waybox, capture_bin, window_bin, lock_bin):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write("""<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><ipc enabled="yes"/></waybox>
</openbox_config>
""")
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    private = {name: os.path.join(workdir, name.lower())
               for name in ("XDG_STATE_HOME", "XDG_DATA_HOME", "XDG_CACHE_HOME")}
    for folder in private.values():
        os.makedirs(folder)
    env = dict(os.environ, **private, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_CONFIG_HOME=cfg, XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="",
               WAYBOX_TEST_GPU_RESET="1",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        if proc.poll() is not None:
            break
        socks = [n for n in os.listdir(runtime)
                 if n.startswith("wayland-") and not n.endswith(".lock")]
        if socks:
            sock = socks[0]
            break
    if sock is None:
        log.close()
        proc.kill()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP

    def logtext():
        log.flush()
        with open(log_path) as f:
            return f.read()

    if "Window capture needs wlroots 0.20" in logtext():
        proc.kill()
        log.close()
        print("SKIP: built against wlroots < 0.20", file=sys.stderr)
        return SKIP

    cenv = dict(env, WAYLAND_DISPLAY=sock)
    failures = []
    clients = []
    lockers = []

    def expect(cond, what):
        if not cond:
            failures.append(what)

    def client(argv):
        c = Client(argv, cenv)
        clients.append(c)
        return c

    def frames(c, until, at="", tries=5):
        """Frames from `c`'s session (each "frame R G B", "failed N" or
        "no-frame") until one is `until` (a colour or a line), at most
        `tries`: all of them, in order."""
        seen = []
        for _ in range(tries):
            got = color(c.cmd(("frame " + at).strip())[0])
            seen.append(got)
            if got == until:
                break
        return seen

    def lock():
        p = subprocess.Popen([lock_bin], env=cenv, stdin=subprocess.PIPE,
                             stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        wbtest.reap_on_exit(p)
        lockers.append(p)
        for _ in range(30):
            line = p.stdout.readline()
            if not line or "locked" in line:
                break
        if "locked" not in (line or ""):
            raise RuntimeError("the locker didn't lock")
        return p

    try:
        win = client([window_bin, "capwin", "-", "launch", "add", "w"])
        if not win.wait_for("configured 300 200"):
            raise RuntimeError("the window never showed")
        time.sleep(0.3)
        shown = [w for w in ipc(runtime, sock, {"request": "get_windows"})["windows"]
                 if w.get("app_id") == "capwin"]
        if not shown:
            raise RuntimeError("the window isn't listed")
        at = f"{shown[0]['x'] + 20} {shown[0]['y'] + 20}"   # on the monitor

        screen = client([capture_bin, "output"])
        if not screen.wait_for("constraints 1280 720"):
            raise RuntimeError("no session for the monitor")
        shared = client([capture_bin, "window", "capwin"])
        if not shared.wait_for("constraints 300 200"):
            raise RuntimeError("no session for the window")

        got = frames(shared, WINDOW)
        if got[-1] != WINDOW:
            raise RuntimeError(f"the window's session doesn't show it: {got}")
        got = frames(screen, WINDOW, at)
        if got[-1] != WINDOW:
            raise RuntimeError(f"the monitor's session doesn't show the window: {got}")

        # 1. Unmapped and mapped again (each session has a frame asked for
        # meanwhile, as a recorder has).
        expect(shared.cmd("frame") == ["no-frame"], "the window's session got a frame "
               "with nothing new")
        win.cmd("unmap")
        got = frames(shared, "no-frame")
        expect(WINDOW not in got, f"the window was captured while unmapped: {got}")
        win.cmd("map")
        if not win.wait_for("configured 300 200"):
            failures.append("the window didn't map again")
        got = frames(shared, WINDOW)
        expect(got[-1] == WINDOW,
               f"mapped again, the window isn't captured in its session: {got}")
        expect(not shared.heard("stopped"), "the window's session stopped at an unmap")
        got = frames(screen, WINDOW, at)
        expect(got[-1] == WINDOW, f"mapped again, the window isn't on the monitor: {got}")

        # 2. Locked.
        locker = lock()
        got = frames(screen, GREEN, at)
        expect(WINDOW not in got, f"the monitor's session showed the window while locked: {got}")
        expect(got[-1] == GREEN, f"the monitor's session doesn't show the lock screen: {got}")
        got = frames(shared, "failed 2", tries=2)
        expect(WINDOW not in got and got[-1] == "failed 2",
               f"the window's session went on while locked: {got}")
        expect(shared.heard("stopped"), "the window's session wasn't told it stopped")
        # Asked for again while locked: refused, as a session stopped at
        # once (not a source left unmade, a protocol error that would
        # disconnect the recorder).
        shared.cmd("new")
        expect(shared.heard("stopped"), "a window session asked for while locked "
               "wasn't refused as stopped")
        got = shared.cmd("frame")
        expect(got and got[0].startswith("failed"),
               f"a window session asked for while locked gave: {got}")

        locker.kill()
        locker.wait()
        got = frames(screen, BLANK, at)
        expect(WINDOW not in got,
               f"the monitor's session showed the window after the locker exited: {got}")
        expect(got[-1] == BLANK,
               f"after the locker exited, the monitor's session isn't blank: {got}")

        locker = lock()
        got = frames(screen, GREEN, at)
        expect(WINDOW not in got, f"with a new locker, the window was captured: {got}")
        locker.stdin.write("unlock\n")
        locker.stdin.flush()
        locker.wait(timeout=5)
        got = frames(screen, WINDOW, at)
        expect(got[-1] == WINDOW, f"after unlocking, the monitor's session doesn't show "
               f"the window: {got}")
        expect(not screen.heard("stopped"), "the monitor's session stopped across the lock")
        shared.cmd("new")
        got = frames(shared, WINDOW)
        expect(got[-1] == WINDOW, f"after unlocking, a new window session doesn't "
               f"capture it: {got}")

        # 3. A GPU reset.
        expect(shared.cmd("frame") == ["no-frame"], "the window's session got a frame "
               "with nothing new")
        win.heard("")
        r = ipc(runtime, sock, {"request": "test_renderer_lost"})
        if not r.get("ok"):
            raise RuntimeError(f"no test GPU reset: {r}")
        # What it showed is gone with the old renderer: it's asked to draw
        # again, and does.
        if not win.wait_for("configured 300 200"):
            failures.append("the window wasn't asked to draw again after the GPU reset")
        for _ in range(30):
            if "wb-renderer re-created" in logtext():
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("the renderer wasn't re-created")
        got = frames(shared, "failed 2", tries=2)
        expect(WINDOW not in got and got[-1] == "failed 2",
               f"the window's session went on after the GPU reset: {got}")
        expect(shared.heard("stopped"), "the window's session wasn't told it stopped "
               "at the GPU reset")
        shared.cmd("new")
        got = frames(shared, WINDOW)
        expect(got[-1] == WINDOW, f"after the GPU reset, a new window session doesn't "
               f"capture it: {got}")
        win.cmd("unmap")
        got = frames(screen, "no-frame", at)
        expect(WINDOW not in got and len(got) > 1,
               f"after the GPU reset, the monitor's session didn't see the window go: {got}")
        win.cmd("map")
        win.wait_for("configured 300 200")
        got = frames(screen, WINDOW, at)
        expect(got[-1] == WINDOW, f"after the GPU reset, the monitor's session doesn't "
               f"show the window: {got}")
        expect(not screen.heard("stopped"), "the monitor's session stopped at the GPU reset")
        expect(proc.poll() is None, "waybox exited")
    except (RuntimeError, OSError, KeyError, IndexError, ValueError) as e:
        failures.append(str(e))
    finally:
        for c in clients:
            if c.proc.poll() is None:
                c.proc.kill()
            c.proc.wait()
        for p in lockers:
            if p.poll() is None:
                p.kill()
            p.wait()
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
                failures.append("waybox did not exit on SIGTERM")
        log.close()

    with open(log_path) as f:
        contents = f.read()
    if proc.returncode != 0:
        failures.append(f"waybox exit status {proc.returncode}")
    if any(s in contents for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(contents[-3000:])
        return 1
    print("integration capture session: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
