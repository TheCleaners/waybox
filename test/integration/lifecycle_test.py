#!/usr/bin/env python3
"""Integration test: random lifecycle sequences, replayable by their seed.

Steps drawn at random, in any order: windows opened, unmapped, mapped
again, closed or their clients killed; the screen locked, unlocked, or its
locker killed (locked it stays, until another locker unlocks); monitors
plugged in and out (all of them too); a pointer added, a button held, and
the pointer removed with it held; rc.xml reloaded. After each step Waybox
must still answer, and list exactly the windows that are mapped; at the end
it must exit cleanly (no sanitizer report).

Runs seed 3 and a fresh one. A failure prints its seed;
WB_LIFECYCLE_SEED=N (or N,M,...) replays that sequence instead
(WB_LIFECYCLE_STEPS=N: how many steps; 80 by default).

Skips (77) without a headless display.

Usage: lifecycle_test.py <waybox> <session_client> <lock_client> <vpointer_client>
"""
import json
import os
import queue
import random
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
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <desktops><number>2</number></desktops>
  <waybox><ipc enabled="yes"/></waybox>
</openbox_config>
"""


class Client:
    """A test client: its output lines, commands on its stdin."""

    def __init__(self, argv, env):
        self.proc = subprocess.Popen(argv, env=env, text=True, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE)
        wbtest.reap_on_exit(self.proc)
        self.lines = queue.Queue()
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.proc.stdout:
            self.lines.put(line.strip())
        self.lines.put(None)

    def wait_for(self, *prefixes, timeout=5.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                line = self.lines.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            if line is None:
                return None
            if line.startswith(prefixes):
                return line
        return None

    def send(self, cmd, answer="ok"):
        try:
            self.proc.stdin.write(cmd + "\n")
            self.proc.stdin.flush()
        except (BrokenPipeError, OSError):
            return None
        return self.wait_for(answer) if answer else True

    def end(self, kill=False):
        if self.proc.poll() is None:
            if kill:
                self.proc.kill()
            else:
                try:
                    self.proc.stdin.close()
                except (BrokenPipeError, OSError):
                    pass
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
                self.proc.wait()


def ipc(runtime, display, request, timeout=5):
    path = os.path.join(runtime, f"waybox-{display}.sock")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
        c.settimeout(timeout)
        c.connect(path)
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
    waybox, session_bin, lock_bin, vpointer_bin = sys.argv[1:]
    # Seed 3 found an output's destruction aborting Waybox (a window sent
    # enter for it as it went): kept, with a fresh one each run.
    given = os.environ.get("WB_LIFECYCLE_SEED") or f"3,{random.SystemRandom().randrange(1 << 32)}"
    steps = int(os.environ.get("WB_LIFECYCLE_STEPS") or 80)
    for seed in (int(s) for s in given.split(",")):
        workdir = tempfile.mkdtemp(prefix="waybox-lifecycle-", dir="/tmp")
        try:
            r = run(waybox, session_bin, lock_bin, vpointer_bin, seed, steps,
                    random.Random(seed), workdir)
        finally:
            shutil.rmtree(workdir, ignore_errors=True)
        if r != 0:
            return r
    return 0


def run(waybox, session_bin, lock_bin, vpointer_bin, seed, steps, rng, workdir):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, WB_RC_XML="", WB_MENU_XML="", XDG_CONFIG_HOME=cfg,
               XDG_STATE_HOME=os.path.join(workdir, "state"), WAYBOX_TEST_OUTPUTS="1",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    sock = None
    for _ in range(50):
        time.sleep(0.1)
        if proc.poll() is not None:
            break
        names = [n for n in os.listdir(runtime) if n.startswith("wayland-") and not n.endswith(".lock")]
        if names and os.path.exists(os.path.join(runtime, f"waybox-{names[0]}.sock")):
            sock = names[0]
            break
    if sock is None:
        proc.kill()
        proc.wait()
        log.close()
        print("SKIP: headless backend did not bring up a display", file=sys.stderr)
        return SKIP
    cenv = dict(env, WAYLAND_DISPLAY=sock)

    windows = {}      # app_id -> [Client, mapped]
    lockers = []      # lock clients alive; the last one holds the lock
    locked = False
    pointer = None    # (Client, button held)
    outputs = [o["name"] for o in ipc(runtime, sock, {"request": "get_outputs"})["outputs"]]
    serial = 0
    done = []
    failures = []

    def listed():
        r = ipc(runtime, sock, {"request": "get_windows"})
        return sorted(w["app_id"] for w in r["windows"] if w["app_id"].startswith("lc-"))

    def check():
        """Waybox answers, and lists exactly the mapped windows (a moment
        for it to see a client go)."""
        if proc.poll() is not None:
            return f"Waybox exited ({proc.returncode})"
        want = sorted(a for a, (c, mapped) in windows.items() if mapped)
        got = None
        for _ in range(40):
            try:
                got = listed()
            except (OSError, ValueError) as e:
                return f"no answer: {e}"
            if got == want:
                return None
            time.sleep(0.05)
        return f"windows listed {got}, mapped {want}"

    def act():
        nonlocal locked, pointer, serial
        choices = ["open", "reload", "output_add", "pointer"]
        if windows:
            choices += ["close", "kill", "toggle_map", "toggle_map"]
        choices.append("unlock" if locked and lockers else "lock")
        if locked and lockers:
            choices.append("locker_dies")
        if outputs:
            choices.append("output_remove")
        what = rng.choice(choices)
        if what == "open":
            if len(windows) >= 6:
                what = "reload"
            else:
                serial += 1
                app = f"lc-{serial}"
                c = Client([session_bin, app, "-", "launch", "add", "main"], cenv)
                # (no configure while locked with no output is fine: it's
                # mapped once it gets one; wait a little, not for it)
                line = c.wait_for("configured", "error", timeout=3)
                if line == "error":
                    return f"open {app}: protocol error"
                windows[app] = [c, line is not None]
                if line is None:
                    # Not mapped yet: map it later, or close it.
                    c.end(kill=True)
                    del windows[app]
                    return f"open {app} (never configured, dropped)"
                return f"open {app}"
        if what == "reload":
            r = ipc(runtime, sock, {"request": "reconfigure"})
            return "reload" if r.get("ok") else f"reload refused: {r}"
        if what in ("close", "kill"):
            app = rng.choice(sorted(windows))
            c, _ = windows.pop(app)
            c.end(kill=(what == "kill"))
            return f"{what} {app}"
        if what == "toggle_map":
            app = rng.choice(sorted(windows))
            c, mapped = windows[app]
            if mapped:
                if c.send("unmap") is None:
                    return f"unmap {app}: no answer"
                windows[app][1] = False
                return f"unmap {app}"
            if c.send("map") is None:
                return f"map {app}: no answer"
            windows[app][1] = c.wait_for("configured", timeout=3) is not None
            return f"map {app}" + ("" if windows[app][1] else " (not configured)")
        if what == "lock":
            c = Client([lock_bin], cenv)
            line = c.wait_for("locked", "finished", timeout=5)
            if line != "locked":
                c.end(kill=True)
                return f"lock: {line}"
            lockers.append(c)
            locked = True
            return "lock"
        if what == "unlock":
            c = lockers.pop()
            c.send("unlock", answer=None)
            c.end()
            for other in lockers:
                other.end(kill=True)
            lockers.clear()
            locked = False
            return "unlock"
        if what == "locker_dies":
            lockers.pop().end(kill=True)
            # Still locked; the next "lock" takes over, and may unlock.
            return "locker killed"
        if what == "output_add":
            if len(outputs) >= 4:
                return "output_add (enough)"
            r = ipc(runtime, sock, {"request": "test_output", "what": "add"})
            if not r.get("ok"):
                return f"output_add: {r}"
            outputs.append(r["name"])
            return f"output_add {r['name']}"
        if what == "output_remove":
            name = rng.choice(outputs)
            r = ipc(runtime, sock, {"request": "test_output", "what": "remove", "name": name})
            if not r.get("ok"):
                return f"output_remove {name}: {r}"
            outputs.remove(name)
            return f"output_remove {name}"
        if what == "pointer":
            if pointer is None:
                c = Client([vpointer_bin], cenv)
                held = rng.random() < 0.5
                c.send(f"move {rng.randrange(-300, 300)} {rng.randrange(-300, 300)}")
                if held:
                    c.send("press")
                pointer = (c, held)
                return "pointer added" + (", button held" if held else "")
            c, held = pointer
            pointer = None
            c.end(kill=rng.random() < 0.5)
            return "pointer removed" + (" (button held)" if held else "")
        return what

    try:
        for i in range(steps):
            what = act()
            done.append(f"{i}: {what}")
            if any(w in what for w in ("refused", ": {", "no answer", "protocol error")) \
                    or what.startswith("lock:"):
                failures.append(f"step {i}: {what}")
                break
            problem = check()
            if problem:
                failures.append(f"step {i} ({what}): {problem}")
                break
    except (OSError, ValueError, KeyError) as e:
        failures.append(f"step {len(done)}: {type(e).__name__}: {e}")
    finally:
        for c, _ in windows.values():
            c.end(kill=True)
        for c in lockers:
            c.end(kill=True)
        if pointer is not None:
            pointer[0].end(kill=True)
        proc.send_signal(signal.SIGTERM)
        try:
            proc.wait(timeout=10)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
        log.close()
    if not failures and proc.returncode not in (0, None):
        failures.append(f"Waybox exit status {proc.returncode}")
    text = open(log_path, errors="replace").read()
    if any(s in text for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer or assertion output:\n" + text[-4000:])
    if failures:
        print(f"lifecycle: FAILED with seed {seed} (replay: WB_LIFECYCLE_SEED={seed})",
              file=sys.stderr)
        print("steps:\n  " + "\n  ".join(done), file=sys.stderr)
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        if "sanitizer" not in failures[-1]:
            print("log tail:\n" + text[-3000:], file=sys.stderr)
        return 1
    print(f"lifecycle: OK ({steps} steps, seed {seed})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
