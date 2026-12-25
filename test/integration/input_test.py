#!/usr/bin/env python3
"""Integration test: who gets keys and buttons.

held: a button or key held in a window as Waybox's own UI opens is let go
there once released.
1. A button held, a card opened by key (Exit's question, About), released,
   the card closed: the window gets the release, and later clicks.
2. The same with another button pressed on a script's card meanwhile.
3. A key held, a menu opened, the key released; Alt held through Alt+Tab
   back to the same window: the window gets every release.

layers: a layer surface's keyboard interactivity, as wlr-layer-shell has it.
1. Exclusive, on the top and overlay layers: the keyboard, whether asked
   for as it opens or later; not lost to a window opened or clicked; the
   topmost layer's first; let go, a window has it again.
2. On demand: the keyboard as it opens (above the windows) and when
   clicked or tapped, on any layer; a window clicked takes it; not while
   an exclusive one has it.
3. None: never, clicked or not; the keyboard goes back at once.
4. The lock screen, Exit's question and a script's card keep the keyboard
   from an exclusive one opened meanwhile, which has it after.

Skips (77) without wtype or a headless display.

Usage: input_test.py <waybox> held|layers <input_client> <vpointer_client> <lock_client>
"""
import json
import os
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
RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <waybox><virtualInput allow="always"/><scripts budget="1000"/></waybox>
  <keyboard>
    <keybind key="W-x"><action name="Exit"/></keybind>
    <keybind key="W-a"><action name="ShowAbout"/></keybind>
    <keybind key="W-m"><action name="ShowMenu"><menu>client-menu</menu></action></keybind>
    <keybind key="A-Tab"><action name="NextWindow"/></keybind>
  </keyboard>
</openbox_config>
"""
LUA = """
wb.bind("W-c", function() wb.card{title = "Card", focus = true, buttons = {"A"}} end)
"""


class Client:
    """A test client: its output's lines, commands on its stdin."""

    def __init__(self, argv, env):
        self.p = wbtest.reap_on_exit(subprocess.Popen(argv, env=env, text=True,
                                                      stdin=subprocess.PIPE, stdout=subprocess.PIPE))
        self.lines = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.lines.append(line.strip())

    def wait(self, want, count=1, timeout=10.0):
        end = time.monotonic() + timeout
        while self.lines.count(want) < count:
            if time.monotonic() > end:
                raise RuntimeError(f"no \"{want}\": {self.lines[-5:]}")
            time.sleep(0.01)

    def __call__(self, cmd):
        n = self.lines.count("ok")
        self.p.stdin.write(cmd + "\n")
        self.p.stdin.flush()
        self.wait("ok", n + 1)


def main():
    if len(sys.argv) != 6 or sys.argv[2] not in ("held", "layers"):
        print(__doc__)
        sys.exit(2)
    if shutil.which("wtype") is None:
        print("SKIP: wtype not found", file=sys.stderr)
        return SKIP
    workdir = tempfile.mkdtemp(prefix="waybox-input-", dir="/tmp")
    try:
        return run(*sys.argv[1:], workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run(waybox, what, input_client, vpointer_client, lock_client, workdir):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC)
    with open(os.path.join(cfg, "waybox", "init.lua"), "w") as f:
        f.write(LUA)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_RUNTIME_DIR=runtime, XDG_CONFIG_HOME=cfg, WB_RC_XML="", WB_MENU_XML="",
               WAYBOX_TEST_TOUCH="1",
               ASAN_OPTIONS=("detect_leaks=1:" if sys.platform.startswith("linux") else "")
               + "exitcode=99")
    env.pop("WAYLAND_DISPLAY", None)
    env.pop("DISPLAY", None)
    log_path = os.path.join(workdir, "waybox.log")
    log = open(log_path, "w")
    proc = wbtest.reap_on_exit(subprocess.Popen([waybox, "--debug"], env=env, stdout=log,
                                                stderr=subprocess.STDOUT))
    failures = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout=5.0):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            if proc.poll() is not None:
                return False
            time.sleep(0.02)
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
    lua = wait_for(lambda: "wb-scripts loaded" in text(), 2.0)

    def ipc(**request):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(5)
            c.connect(os.path.join(runtime, f"waybox-{sock}.sock"))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)

    def windows():
        return {w["app_id"]: w for w in ipc(request="get_windows")["windows"]}

    def keys(*args):
        subprocess.run(["wtype", *args], env=cenv, capture_output=True, timeout=10)

    def combo(key):
        keys("-M", "logo", "-k", key, "-m", "logo")

    client = Client([input_client], cenv)
    pointer = Client([vpointer_client], cenv)

    def point(x, y):
        pointer("move -9000 -9000")
        pointer(f"move {x} {y}")

    def click():
        pointer("press")
        pointer("release")

    def center(app):
        w = windows()[app]
        return w["x"] + w["width"] // 2, w["y"] + w["height"] // 2

    def since(n, *kinds):
        """What the client got after its line `n`. (Waybox has done what was
        asked: each program asking waits for that. What it sent the client
        for it comes before the answer to a "sync".)"""
        client("sync")
        return [l for l in client.lines[n:] if l.split()[0] in kinds]

    def held():
        client("top a 400 300")
        point(*center("a"))

        def clicks(after):
            n = len(client.lines)
            click()
            got = since(n, "btn")
            if got != ["btn a 272 down", "btn a 272 up"]:
                failures.append(f"{after}: a click then gave the window {got}")

        clicks("at first")
        # 1.
        for key, card in (("x", "Exit's question"), ("a", "the About card")):
            n = len(client.lines)
            pointer("press")
            combo(key)
            pointer("release")
            got = since(n, "btn")
            keys("-k", "Escape")
            if got != ["btn a 272 down", "btn a 272 up"]:
                failures.append(f"a button held as {card} opened: the window got {got}")
            clicks(f"after {card}")
        # 2.
        if lua:
            n = len(client.lines)
            pointer("press")
            combo("c")
            opened = r"wb-script-card open init\.lua: Card at (-?\d+),(-?\d+) (\d+)x(\d+)"
            if not wait_for(lambda: re.search(opened, text())):
                failures.append("the script's card didn't open")
                return
            x, y, w, _ = map(int, re.search(opened, text()).groups())
            point(x + w // 2, y + 4)
            pointer("press right")
            pointer("release")
            pointer("release right")
            keys("-k", "Escape")
            got = since(n, "btn")
            if got != ["btn a 272 down", "btn a 272 up"]:
                failures.append(f"a button held as another was pressed on a card: the window got {got}")
            point(*center("a"))
            clicks("after the script's card")
        # 3.
        for label, args in (
                ("a key held as a menu opened", ("-P", "b", "-M", "logo", "-k", "m", "-m", "logo",
                                                 "-p", "b", "-k", "Escape")),
                ("Alt held through Alt+Tab", ("-M", "alt", "-P", "Alt_L", "-k", "Tab",
                                              "-p", "Alt_L", "-m", "alt"))):
            n = len(client.lines)
            keys(*args)
            got = since(n, "key", "kleave")
            down = [l.split()[2] for l in got if l.endswith("down")]
            stuck = [k for k in down if f"key a {k} up" not in got]
            if not down or stuck or "kleave a" in got:
                failures.append(f"{label}: the window got {got}")

    def layers():
        client("top a 300 200")
        client("top b 200 150")
        a_at = (windows()["a"]["x"] + 5, windows()["a"]["y"] + 5)

        def typed(want, when):
            """A key typed: `want` gets it, and nothing else does."""
            n = len(client.lines)
            keys("-k", "q")
            got = sorted({l.split()[1] for l in since(n, "key") if l.endswith("down")})
            if got != ([want] if want else []):
                failures.append(f"{when}: a key went to {got}, not {want}")

        def click_on(where):
            point(*where)
            click()

        middle = (640, 360)
        click_on(a_at)
        typed("a", "a window clicked")
        # 1.
        for layer, name in ((2, "top"), (3, "overlay")):
            client(f"layer l {layer} 1 200 100")
            typed("l", f"{name}, exclusive")
            client("top c 200 150")
            typed("l", f"{name}, exclusive, a window opened")
            client("destroy c")
            click_on(a_at)
            typed("l", f"{name}, exclusive, a window clicked")
            client("destroy l")
            typed("a", f"{name}, exclusive, closed")
            client(f"layer l {layer} 0 200 100")
            typed("a", f"{name}, none")
            client("kb l 1")
            typed("l", f"{name}, none then exclusive")
            client("kb l 0")
            typed("a", f"{name}, exclusive then none")
            client("kb l 1")
            client("setlayer l 1")
            click_on(a_at)
            typed("a", f"{name}, exclusive, then moved below the windows, a window clicked")
            client("setlayer l 3")
            typed("l", "exclusive, moved up to the overlay layer")
            client("destroy l")
        client("layer t 2 1 200 100")
        client("layer o 3 1 200 100")
        typed("o", "exclusive on top, then on overlay")
        client("layer u 2 1 200 100")
        typed("o", "another on top")
        client("destroy o")
        typed("u", "the overlay one closed")
        client("layer d 3 2 400 300")
        typed("u", "an exclusive one on top, one on demand opened on overlay")
        click_on((middle[0] + 150, middle[1] + 120))
        typed("u", "an exclusive one on top, the one on demand clicked")
        client("destroy d")
        client("destroy u")
        typed("t", "one of two on top closed")
        client("destroy t")
        typed("a", "all closed")
        # 2.
        for layer, name in ((2, "top"), (3, "overlay")):
            client(f"layer l {layer} 2 200 100")
            typed("l", f"{name}, on demand, as it opens")
            click_on(a_at)
            typed("a", f"{name}, on demand, a window clicked")
            click_on(middle)
            typed("l", f"{name}, on demand, clicked")
            click_on(a_at)
            n = len(client.lines)
            for event in ("down", "up"):
                ipc(request="test_touch", event=event, id=1, x=middle[0] / 1280, y=middle[1] / 720)
            if since(n, "touch") != ["touch l"]:
                failures.append(f"a tap on it went to {since(n, 'touch', 'btn')}")
            typed("l", f"{name}, on demand, tapped")
            client("kb l 0")
            typed("a", f"{name}, on demand then none")
            # 3.
            click_on(middle)
            typed("a", f"{name}, none, clicked")
            client("destroy l")
        client("destroy b")
        client("layer l 1 2 1200 700")
        typed("a", "bottom, on demand, as it opens")
        click_on((1200, 690))
        typed("l", "bottom, on demand, clicked")
        click_on(a_at)
        typed("a", "bottom, on demand, a window clicked")
        client("destroy l")
        # 4.
        locker = Client([lock_client], cenv)
        locker.wait("locked")
        client("layer l 3 1 200 100")
        typed(None, "locked, an exclusive one opened")
        try:
            locker.wait("key", timeout=2.0)
        except RuntimeError:
            failures.append("locked, an exclusive one opened: the lock screen got no key")
        client("kb l 0")
        client("kb l 1")
        typed(None, "locked, asked again")
        locker.p.stdin.write("unlock\n")
        locker.p.stdin.flush()
        locker.p.wait(timeout=5)
        typed("l", "unlocked")
        client("destroy l")
        for key, card in (("x", "Exit's question"), ("c", "a script's card")):
            if key == "c" and not lua:
                continue
            combo(key)
            client("layer l 3 1 200 100")
            typed(None, f"{card} up, an exclusive one opened")
            keys("-k", "Escape")
            typed("l", f"{card} closed")
            client("destroy l")
        typed("a", "at the end")

    try:
        (held if what == "held" else layers)()
        if proc.poll() is not None:
            failures.append(f"waybox exited ({proc.returncode})")
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as e:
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
    t = text()
    if proc.returncode != 0:
        failures.append(f"waybox exit status {proc.returncode}")
    if any(s in t for s in ("Sanitizer", "Assertion", "runtime error")):
        failures.append("sanitizer/assert output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-3000:])
        return 1
    print(f"integration input {what}: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
