#!/usr/bin/env python3
"""Integration test: monitors coming and going while the screen is locked.

A window (red) is fullscreen on the right one of two monitors. Locked, the
left monitor goes (the other moves to its place), and another comes. All
the while the window's monitor is captured, as fast as it goes: no frame
may show anything but the lock screen's colors or black. Keys and clicks
sent as the monitors change mustn't reach the window either. Unlocked, the
window is back, and typing reaches it. Several rounds, the last with the
locker killed (blank then, and as strict).

Skips (77) without foot, wtype, wlrctl or a headless display.

Usage: session_lock_outputs_test.py <waybox> <lock_client> <screencopy_client>
"""
import json
import os
import queue
import re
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
ROUNDS = 5
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><virtualInput allow="always"/></waybox>
</openbox_config>
"""
# The lock surface, session_lock.cpp's kBlank, and nothing at all.
ALLOWED = {(0, 255, 0), (20, 20, 20), (0, 0, 0)}
RED = (255, 0, 0)


class Proc:
    """A program, its output's lines read in the background."""

    def __init__(self, argv, env):
        self.p = wbtest.reap_on_exit(subprocess.Popen(
            argv, env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))
        self.q = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.q.put(line.strip())
        self.q.put(None)

    def wait_for(self, want, timeout=10.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                line = self.q.get(timeout=max(0.01, end - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            if line == want:
                return True
        return False

    def rest(self, timeout=10.0):
        """Its stdin closed: what it still says."""
        self.p.stdin.close()
        lines = []
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            try:
                line = self.q.get(timeout=max(0.01, end - time.monotonic()))
            except queue.Empty:
                break
            if line is None:
                break
            lines.append(line)
        return lines


def main():
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    for tool in ("foot", "wtype", "wlrctl"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} not found", file=sys.stderr)
            return SKIP
    workdir = tempfile.mkdtemp(prefix="waybox-lockout-", dir="/tmp")
    try:
        return run(*sys.argv[1:], workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run(waybox, lock_client, screencopy, workdir):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               WLR_HEADLESS_OUTPUTS="2", WAYBOX_TEST_OUTPUTS="1", XDG_RUNTIME_DIR=runtime,
               XDG_CONFIG_HOME=cfg, WB_RC_XML="", WB_MENU_XML="",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    failures = []

    def wait_for(pred, timeout=5.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            if proc.poll() is not None:
                return False
            time.sleep(0.05)
        return False

    def socket_name():
        return next((n for n in os.listdir(runtime)
                     if n.startswith("wayland-") and not n.endswith(".lock")
                     and os.path.exists(os.path.join(runtime, f"waybox-{n}.sock"))), None)

    if not wait_for(socket_name):
        proc.kill()
        proc.wait()
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP
    sock = socket_name()
    cenv = dict(env, WAYLAND_DISPLAY=sock)

    def ipc(**request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(10)
            c.connect(os.path.join(runtime, f"waybox-{sock}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)

    def outputs():
        """Their names, from the left."""
        return [o["name"] for o in sorted(ipc(request="get_outputs")["outputs"],
                                          key=lambda o: o["x"])]

    def tool(*argv):
        subprocess.run(argv, env=cenv, capture_output=True, timeout=10)

    typed_path = os.path.join(workdir, "typed")

    def typed():
        """What the window got: the lines typed (and clicks: it asks for them)."""
        if not os.path.exists(typed_path):
            return []
        with open(typed_path, errors="replace") as f:
            return f.read().splitlines()

    def colors(lines):
        return {tuple(map(int, l.split()[1:4])): int(l.split()[4])
                for l in lines if l.startswith("color ")}

    def seen(output):
        """The colors `output` shows now."""
        w = Proc([screencopy, "watch", output], cenv)
        w.wait_for("watching")
        return set(colors(w.rest()))

    def typed_is(want):
        tool("wtype", want[-1])
        tool("wtype", "-k", "Return")
        return wait_for(lambda: typed() == want, 10.0)

    def steps():
        # Fullscreen from its start, on the monitor with the pointer.
        tool("wlrctl", "pointer", "move", "5000", "100")
        with open(os.path.join(workdir, "foot.ini"), "w") as f:
            f.write("")
        wbtest.reap_on_exit(subprocess.Popen(
            ["foot", "-c", os.path.join(workdir, "foot.ini"), "-F",
             "-o", "colors-dark.background=ff0000", "-o", "colors.background=ff0000",
             "sh", "-c", f"printf '\\033[?1000h\\033[?25l'; while read -r x; do "
             f"printf '%s\\n' \"$x\" >> {typed_path}; done"],
            env=cenv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL))
        if not wait_for(lambda: ipc(request="get_windows")["windows"], 10):
            failures.append("setup: foot didn't open")
            return
        want = []
        checked = 0
        for n in range(ROUNDS):
            left, right = outputs()
            if not wait_for(lambda: RED in seen(right)):
                failures.append(f"round {n}: setup: the window isn't on {right}")
                return
            want.append(f"open{n}")
            if not typed_is(want):
                failures.append(f"round {n}: typing doesn't reach the window: {typed()}")
                return
            locker = Proc([lock_client], cenv)
            if not locker.wait_for("locked"):
                failures.append(f"round {n}: no lock")
                return
            if n == ROUNDS - 1:
                locker.p.kill()
                locker.p.wait()
            watcher = Proc([screencopy, "watch", right], cenv)
            if not watcher.wait_for("watching"):
                failures.append(f"round {n}: no capture")
                return
            cover = {(20, 20, 20)} if n == ROUNDS - 1 else {(0, 255, 0)}
            stop = threading.Event()

            def meddle():
                while not stop.is_set():
                    tool("wtype", "x")
                    tool("wlrctl", "pointer", "click", "left")
            hands = threading.Thread(target=meddle)
            hands.start()
            try:
                time.sleep(0.1)
                ipc(request="test_output", what="remove", name=left)
                time.sleep(0.2)
                # (the lock surface moved along with its monitor)
                if not wait_for(lambda: seen(right) == cover):
                    failures.append(f"round {n}: locked, {right} settled on {seen(right)}, "
                                    f"not {cover}")
                added = ipc(request="test_output", what="add")
                time.sleep(0.3)
            finally:
                stop.set()
                hands.join()
            lines = watcher.rest()
            shown = colors(lines)
            frames = int(lines[-1].split()[1]) if lines and lines[-1].startswith("frames ") else 0
            checked += frames
            if frames < 10:
                failures.append(f"round {n}: only {frames} frames captured")
            others = {c: k for c, k in shown.items() if c not in ALLOWED}
            if others:
                failures.append(f"round {n}: locked, {right} showed (color: frames, of {frames}): "
                                f"{dict(list(others.items())[:6])}")
            if not added.get("ok"):
                failures.append(f"round {n}: {added}")
                return
            if n == ROUNDS - 1:
                locker = Proc([lock_client], cenv)
                if not locker.wait_for("locked"):
                    failures.append(f"round {n}: no new locker")
                    return
            locker.p.stdin.write("unlock\n")
            locker.p.stdin.flush()
            locker.p.wait(timeout=5)
            # What it got while locked would come first.
            want.append(f"after{n}")
            if not typed_is(want):
                failures.append(f"round {n}: unlocked, the window got {typed()[-2:]}")
                return
            if not wait_for(lambda: RED in seen(right)):
                failures.append(f"round {n}: unlocked, the window isn't shown")
                return
            # For the next round: on the right one again.
            if n < ROUNDS - 1:
                ipc(request="action", action="ToggleFullscreen")
                ipc(request="action", action="MoveResizeTo", monitor=added["name"])
                ipc(request="action", action="ToggleFullscreen")
        print(f"{checked} frames captured while locked")

    try:
        steps()
        if proc.poll() is not None:
            failures.append(f"waybox exited ({proc.returncode})")
    except (OSError, ValueError, KeyError, subprocess.TimeoutExpired) as e:
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
            failures.append("waybox did not exit on SIGTERM")
        log.close()
    with open(log_path, errors="replace") as f:
        t = f.read()
    if any(s in t for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-3000:])
        return 1
    print("integration session_lock_outputs: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
