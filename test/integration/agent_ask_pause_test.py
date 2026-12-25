#!/usr/bin/env python3
"""Integration test: a card's input pause (InputPause) counts from when the
card can be seen, by when a key, a click or a touch was made, however late
Waybox handles it (doc/agent-tools.md, "The dialog resists rushed or
tricked answers").

A. Keys and clicks as a real keyboard's and mouse's (XTEST, Waybox on the
   X11 backend inside Xvfb), with cards drawn slowly
   (WAYBOX_TEST_ASK_DRAW_MS, longer than the pause):
   1. typed while a card is being drawn (a question, a private window's, a
      level's, a provider's, the resume card): no answer;
   2. pressed within the pause, handled after it (Waybox busy drawing): no
      answer, a key or a click;
   3. pressed as the card changes (another question waits behind it): no
      answer; once it's been seen again and the pause is over, they count,
      with yet another question just come to wait (nothing moves then).
B. Touches (WAYBOX_TEST_TOUCH) on headless monitors:
   1. one made within the pause, handled after it: no answer; one with a
      time that can't be this clock's: counts once the pause is over;
   2. the monitor off: never seen, no answer; on again: seen anew;
   3. the monitor unplugged: the card on another; with none left it waits,
      and shows on the next one plugged in;
   4. questions that keep coming, or are asked and withdrawn in turns,
      behind one: it can still be allowed, and denied.

A is skipped without Xvfb or python3-xlib; all (exit 77) without the Python
GObject bindings.

Usage: agent_ask_pause_test.py <waybox> <power_client>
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
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))
QUESTION = {"profile": "trusted", "label": "laptop", "agent_claim": "Claude Code",
            "provider": "Waybox", "provider_id": "org.waybox.Waybox", "tool": "close_window",
            "sensitivity": "destroy", "summary": ["window: \"wb-1\""], "arguments": "window: \"wb-1\"",
            "digest": "sha256:x", "scopes": ["once"], "timed_for": 900}
CHANGE = {"kind": "level", "title": "Allow assistants more?",
          "lines": ["[Levels] destroy=ask   (now: unset)"], "digest": "sha256:y"}
DRAW_MS = 500
failures = []


def wait_for(pred, timeout=15.0):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.01)
    return pred()


class Session:
    """A Waybox of its own with the stand-in hub."""

    def __init__(self, waybox, env):
        self.work = tempfile.mkdtemp(prefix="waybox-askp-", dir="/tmp")
        self.run = os.path.join(self.work, "run")
        os.makedirs(self.run, 0o700)
        os.makedirs(os.path.join(self.work, "config", "agents", "tools"))
        with open(os.path.join(self.work, "config", "agents", "tools", "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nEnabled=true\n")
        self.cmd, self.out = os.path.join(self.work, "cmd"), os.path.join(self.work, "out")
        open(self.cmd, "w").close()
        open(self.out, "w").close()
        self.env = dict(os.environ, WLR_RENDERER="pixman", XDG_RUNTIME_DIR=self.run, HOME=self.work,
                        XDG_CONFIG_HOME=os.path.join(self.work, "config"),
                        XDG_CONFIG_DIRS=os.path.join(self.work, "etc"),
                        XDG_DATA_HOME=os.path.join(self.work, "data"),
                        XDG_STATE_HOME=os.path.join(self.work, "state"),
                        XDG_CACHE_HOME=os.path.join(self.work, "cache"),
                        WB_RC_XML="/dev/null", WB_MENU_XML="", STANDIN_CMD=self.cmd, STANDIN_OUT=self.out,
                        WAYBOX_AGENT_HUB=f"{sys.executable} {os.path.join(HERE, 'agent_ask_standin.py')}")
        for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
            self.env.pop(k, None)
        self.env.update(env)
        self.log_path = os.path.join(self.work, "waybox.log")
        try:
            with open(self.log_path, "w") as log:
                self.proc = subprocess.Popen([waybox, "--debug"], env=self.env, stdout=log,
                                             stderr=subprocess.STDOUT)
        except OSError:
            shutil.rmtree(self.work, ignore_errors=True)
            raise
        wbtest.reap_on_exit(self.proc)
        if not wait_for(lambda: "ready" in self.events()):
            failures.append("the stand-in hub didn't connect")

    def text(self):
        with open(self.log_path, errors="replace") as f:
            return f.read()

    def events(self):
        with open(self.out) as f:
            return f.read().splitlines()

    def send(self, what):
        """Asked (its id: Waybox's log names it before it draws the card)."""
        queued = re.compile(r"wb-ask queued (\d+) ")
        n = len(queued.findall(self.text()))
        with open(self.cmd, "a") as f:
            f.write(json.dumps(what) + "\n")
        wait_for(lambda: len(queued.findall(self.text())) > n)
        got = queued.findall(self.text())
        return int(got[-1]) if len(got) > n else None

    def ask(self, pause, **over):
        return self.send({"ask": dict(QUESTION, input_pause_ms=pause, **over)})

    def confirm(self, pause, **over):
        return self.send({"confirm": dict(CHANGE, input_pause_ms=pause, **over)})

    def close(self, qid, shown=True):
        """Withdrawn (one only waiting: nothing says when it's gone)."""
        with open(self.cmd, "a") as f:
            f.write(json.dumps({"close": qid}) + "\n")
        if not shown:
            return
        wait_for(lambda: f"wb-ask withdrawn {qid}\n" in self.text())

    def seen(self, qid):
        return self.text().count(f"wb-ask seen {qid}\n")

    def wait_seen(self, qid, times=1):
        if not wait_for(lambda: self.seen(qid) >= times):
            failures.append(f"{qid} wasn't seen ({times})")
            return False
        return True

    def answer(self, qid, timeout=0.0):
        """What the log says it was answered."""
        found = lambda: re.findall(rf"wb-ask answer {qid} (\S+)", self.text())
        if timeout:
            wait_for(found, timeout)
        return found()[-1] if found() else None

    def ipc(self, request):
        name = next(n for n in os.listdir(self.run) if n.startswith("waybox-") and n.endswith(".sock"))
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as c:
            c.settimeout(10)
            c.connect(os.path.join(self.run, name))
            c.sendall((json.dumps(request) + "\n").encode())
            buf = b""
            while not buf.endswith(b"\n"):
                chunk = c.recv(65536)
                if not chunk:
                    break
                buf += chunk
        return json.loads(buf)

    def rect(self, qid):
        return [int(v) for v in re.findall(rf"wb-ask rect {qid} (-?\d+) (-?\d+) (\d+) (\d+)", self.text())[-1]]

    def yes_button(self, qid):
        """The middle of a confirmation's Allow, at its bottom right."""
        x, y, w, h = self.rect(qid)
        return x + w - 22 - 15, y + h - 22 - 12

    def end(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                if self.proc.wait(timeout=20) != 0:
                    failures.append(f"Waybox ended with {self.proc.returncode}")
            except subprocess.TimeoutExpired:
                failures.append("Waybox didn't end")
                self.proc.kill()
                self.proc.wait()
        if failures:
            print(self.text()[-3000:], file=sys.stderr)
        shutil.rmtree(self.work, ignore_errors=True)


def keys_and_clicks(waybox):
    try:
        from Xlib import X, XK, display as xdisplay
        from Xlib.ext import xtest
    except ImportError:
        print("SKIP keys and clicks: python3-xlib not found", file=sys.stderr)
        return
    if shutil.which("Xvfb") is None:
        print("SKIP keys and clicks: Xvfb not found", file=sys.stderr)
        return
    xvfb, x_display = wbtest.start_xvfb(["-screen", "0", "1600x1000x24", "-nolisten", "tcp", "-noreset"],
                                        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    wbtest.reap_on_exit(xvfb)
    s = None
    try:
        d = xdisplay.Display(x_display)
        for atom in ("WM_PROTOCOLS", "WM_DELETE_WINDOW", "_NET_WM_NAME", "UTF8_STRING", "_NET_WM_PID"):
            d.intern_atom(atom)
        d.sync()
        s = Session(waybox, {"DISPLAY": x_display, "WLR_BACKENDS": "x11", "WLR_X11_OUTPUTS": "1",
                             "WAYBOX_TEST_ASK_DRAW_MS": str(DRAW_MS)})
        w = d.screen().root.query_tree().children[-1]
        g = w.get_geometry()

        def point(x, y):
            xtest.fake_input(d, X.MotionNotify, x=g.x + x, y=g.y + y)
            d.sync()

        def key(*names):
            for name in names:
                code = d.keysym_to_keycode(XK.string_to_keysym(name))
                xtest.fake_input(d, X.KeyPress, code)
                xtest.fake_input(d, X.KeyRelease, code)
            d.sync()

        point(g.width // 2, 5)
        w.set_input_focus(X.RevertToParent, X.CurrentTime)
        d.sync()

        # 1 (Right, then Return: the first yes)
        def typed_ahead(what, qid):
            key("Right", "Return")
            if s.wait_seen(qid):
                # (what's queued before the pause's end, handled by now)
                time.sleep(0.2)
            if s.answer(qid):
                failures.append(f"{what}: keys typed while it was being drawn answered {s.answer(qid)}")

        for what, send in (
                ("a question", lambda: s.ask(200)),
                ("a private window's question", lambda: s.ask(200, kind="ask_private")),
                ("a level's confirmation", lambda: s.confirm(200)),
                ("a provider's card", lambda: s.confirm(200, kind="provider", lines=["Id: org.x.P", "Name: P"]))):
            qid = send()
            if qid is None:
                failures.append(f"{what} wasn't asked")
                continue
            typed_ahead(what, qid)
            s.close(qid)

        # 2
        q = s.ask(DRAW_MS - 100, expanded=True, arguments="QUJD" * 200)
        if s.wait_seen(q):
            key("Down", "Right", "Return")  # (Down: drawn again, past the pause's end)
            time.sleep((DRAW_MS + 400) / 1000)
            if s.answer(q):
                failures.append(f"keys pressed within the pause, handled after it, answered {s.answer(q)}")
            # (drawn four times by now, its arguments wrapped once)
            if len(re.findall(rf"wb-ask wrapped {q} rows=\d\d", s.text())) != 1:
                failures.append("the arguments weren't wrapped once: " +
                                str(re.findall(rf"wb-ask wrapped {q} .*", s.text())))
        s.close(q)
        c = s.confirm(DRAW_MS - 100)
        if s.wait_seen(c):
            key("Down")
            point(*s.yes_button(c))
            xtest.fake_input(d, X.ButtonPress, 1)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            time.sleep((DRAW_MS * 2 + 400) / 1000)
            if s.answer(c):
                failures.append(f"a click within the pause, handled after it, answered {s.answer(c)}")
            # (the same click now: it's on Allow, and counts)
            xtest.fake_input(d, X.ButtonPress, 1)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            if s.answer(c, 5) != "yes":
                failures.append(f"a click after the pause: {s.answer(c)}")
            if not s.answer(c):
                return  # (the rest would only wait for it)
        point(g.width // 2, 5)
        wait_for(lambda: f"wb-ask done {c}\n" in s.text())

        # 3
        q = s.ask(300)
        s.wait_seen(q)
        time.sleep((300 + DRAW_MS + 200) / 1000)
        q2 = s.ask(300)
        key("Right", "Return")
        s.wait_seen(q, 2)
        time.sleep((300 + DRAW_MS + 200) / 1000)
        if s.answer(q):
            failures.append(f"keys pressed as the card changed answered {s.answer(q)}")
        q3 = s.ask(300)
        key("Right", "Return")
        if s.answer(q, 5) != "once":
            failures.append(f"keys after the pause, a third question just asked: {s.answer(q)} (wanted once)")
        s.wait_seen(q2)
        s.close(q3, shown=False)
        s.close(q2)
    finally:
        if s is not None:
            s.end()
        wbtest.stop_xvfb(xvfb)


def touches(waybox, power_client):
    s = Session(waybox, {"WLR_BACKENDS": "headless", "WAYBOX_TEST_TOUCH": "1", "WAYBOX_TEST_OUTPUTS": "1"})
    try:
        def tap(qid, ago=0, across=0):
            """The confirmation's Allow touched, `ago` ms ago."""
            outs = s.ipc({"request": "get_outputs"})["outputs"]
            left, top = min(o["x"] for o in outs), min(o["y"] for o in outs)
            width = max(o["x"] + o["width"] for o in outs) - left
            height = max(o["y"] + o["height"] for o in outs) - top
            x, y = s.yes_button(qid)
            x -= across
            for event in ("down", "frame", "up", "frame"):
                s.ipc({"request": "test_touch", "event": event, "id": 0, "ago": ago,
                       "x": (x - left) / width, "y": (y - top) / height})

        def refused(what, qid):
            time.sleep(0.1)
            if s.answer(qid):
                failures.append(f"{what} answered {s.answer(qid)}")

        def accepted(what, qid):
            if s.answer(qid, 5) != "yes":
                failures.append(f"{what}: {s.answer(qid)} (wanted yes)")
                return
            wait_for(lambda: f"wb-ask done {qid}\n" in s.text())

        # 1
        c = s.confirm(1000)
        s.wait_seen(c)
        tap(c)
        refused("a touch within the pause", c)
        time.sleep(1.2)
        tap(c, ago=1100)
        refused("a touch made within the pause, handled after it", c)
        tap(c, ago=900_000_000)
        accepted("a touch after the pause, its time another clock's", c)

        # 2
        sock = next(n for n in os.listdir(s.run) if n.startswith("wayland-") and not n.endswith(".lock"))

        def power(what):
            subprocess.run([power_client, what], env=dict(s.env, WAYLAND_DISPLAY=sock), check=True,
                           timeout=20, stdout=subprocess.DEVNULL)
            if not wait_for(lambda: s.text().rfind(f"wb-output-power HEADLESS-1 {what}") >
                            s.text().rfind("wb-output-power HEADLESS-1 " + ("on" if what == "off" else "off"))):
                failures.append(f"the monitor didn't go {what}")
        c = s.confirm(200)
        s.wait_seen(c)
        time.sleep(0.5)
        power("off")
        tap(c)
        refused("a touch with the monitor off", c)
        power("on")
        s.wait_seen(c, 2)
        time.sleep(0.5)
        tap(c)
        accepted("a touch, the monitor on again", c)
        power("off")
        c = s.confirm(200)
        time.sleep(0.6)
        tap(c)
        refused("a touch on a card shown with the monitor off", c)
        if s.seen(c):
            failures.append("a card counted as seen with the monitor off")
        power("on")
        s.wait_seen(c)
        time.sleep(0.5)
        tap(c)
        accepted("a touch on a card seen once the monitor was on", c)

        # 3
        c = s.confirm(200)
        s.wait_seen(c)
        second = s.ipc({"request": "test_output", "what": "add"})["name"]
        time.sleep(0.3)
        n = s.seen(c)
        s.ipc({"request": "test_output", "what": "remove", "name": "HEADLESS-1"})
        s.wait_seen(c, n + 1)
        s.ipc({"request": "test_output", "what": "remove", "name": second})
        time.sleep(0.3)
        if s.text().rfind(f"wb-ask hold {c}\n") < s.text().rfind(f"wb-ask open {c} "):
            failures.append("a card is open with no monitor left")
        n = s.seen(c)
        s.ipc({"request": "test_output", "what": "add"})
        if s.wait_seen(c, n + 1):
            time.sleep(0.5)
            tap(c)
            accepted("a touch on the monitor plugged in", c)

        # 4
        def crowd(turns):
            behind = []
            end = time.time() + 2
            while time.time() < end:
                behind.append(s.confirm(500))
                time.sleep(0.05)
                if turns:
                    s.close(behind.pop(), shown=False)
                time.sleep(0.05)
            return behind
        for turns in (False, True):
            for want, across in (("yes", 0), ("deny", 85)):
                c = s.confirm(500)
                s.wait_seen(c)
                rest = [] if turns else [s.confirm(500)]
                rest += crowd(turns)
                tap(c, across=across)
                if s.answer(c, 0.3) != want:
                    failures.append(f"questions {'asked and withdrawn' if turns else 'asked'} without end: "
                                    f"a touch answered {s.answer(c)} (wanted {want})")
                    s.close(c)
                for r in rest:
                    s.close(r, shown=False)
                wait_for(lambda: f"wb-ask done {c}\n" in s.text())
    finally:
        s.end()


def main():
    waybox, power_client = sys.argv[1:3]
    try:
        import gi
        gi.require_version("Gio", "2.0")
    except (ImportError, ValueError):
        print("SKIP: the GObject bindings not found", file=sys.stderr)
        return SKIP
    touches(waybox, power_client)
    keys_and_clicks(waybox)
    for f in failures:
        print("FAIL:", f, file=sys.stderr)
    if not failures:
        print("ok")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
