#!/usr/bin/env python3
"""Integration test: ending a stuck window (#411).

Stub windows (activate_client: one that stays when asked to close, and
on its stdin hangs or ignores SIGTERM), each focused as it shows.

1. s1 hangs; Close (Alt+F4) asks it and pings it: unanswered, it's
   marked not responding (its titlebar says so). Close again: a card
   asks "isn't responding": Escape waits (s1 still runs); its
   titlebar's close button asks too, then Tab and Return choose End
   Program: its program is ended at once
   (SIGKILL).
2. s2 hangs for a while; Close, then Close again: the card. s2 answers
   again: it's no longer marked, its titlebar is its own again, and the
   card goes by itself.
3. The switcher (Alt held, s3 focused, s3 ignoring SIGTERM): Delete on
   s2 (asked, it stays): its row says "closing…", then that it didn't
   close. Tab to s3, Shift+Delete: "ending…", then that it didn't end;
   Delete then forces it (SIGKILL).
4. s4 hangs a while and is focused: marked (no Close), then not.
5. ClickToKill (Ctrl+Alt+Escape, as the shipped rc.xml): the pointer
   changes; Escape cancels; again, a click on s4's titlebar ends its
   program.

Skips (exit 77) without wtype or wlrctl, or a headless display.

Usage: stuck_window_test.py <waybox> <activate_client>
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

RC = """<?xml version="1.0" encoding="UTF-8"?>
<openbox_config xmlns="http://openbox.org/3.4/rc">
  <keyboard>
    <keybind key="A-Tab"><action name="NextWindow"/></keybind>
    <keybind key="A-F4"><action name="Close"/></keybind>
    <keybind key="C-A-Escape"><action name="ClickToKill"/></keybind>
  </keyboard>
</openbox_config>
"""


def main():
    if len(sys.argv) != 3:
        print(__doc__)
        sys.exit(2)
    waybox, stub_bin = sys.argv[1:]
    for tool in ("wtype", "wlrctl"):
        if shutil.which(tool) is None:
            print(f"SKIP: {tool} not found", file=sys.stderr)
            sys.exit(SKIP)
    workdir = tempfile.mkdtemp(prefix="waybox-stuck-", dir="/tmp")
    try:
        return run(waybox, stub_bin, workdir)
    finally:
        shutil.rmtree(workdir, ignore_errors=True)


def run(waybox, stub_bin, workdir):
    cfg = os.path.join(workdir, "config")
    os.makedirs(os.path.join(cfg, "waybox"))
    with open(os.path.join(cfg, "waybox", "rc.xml"), "w") as f:
        f.write(RC)
    runtime = os.path.join(workdir, "run")
    os.makedirs(runtime, 0o700)
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman",
               XDG_CONFIG_HOME=cfg, XDG_RUNTIME_DIR=runtime,
               XDG_STATE_HOME=os.path.join(workdir, "state"), WB_RC_XML="", WB_MENU_XML="",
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
    cenv = dict(env, WAYLAND_DISPLAY=sock)
    failures = []
    kids = []

    def text():
        log.flush()
        return open(log_path).read()

    def settle(check, timeout=3.0):
        end = time.time() + timeout
        while not check():
            if time.time() >= end:
                return False
            time.sleep(0.1)
        return True

    def expect(check, what, timeout=3.0):
        if not settle(check, timeout):
            failures.append(what)
            return False
        return True

    def keys(*args):
        subprocess.run(["wtype", *args], env=cenv, capture_output=True)

    def ipc(request):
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

    def geom(app_id):
        for w in ipc({"request": "get_windows"}).get("windows", []):
            if w["app_id"] == app_id:
                return (w["x"], w["y"], w["width"], w["height"])
        return None

    def stub(app_id, title):
        # (with Waybox's frame: its titlebar)
        s = subprocess.Popen([stub_bin, app_id],
                             env=dict(cenv, ACTIVATE_TITLE=title, ACTIVATE_SSD="1"),
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        kids.append(s)
        if s.stdout.readline().strip() != "configured":
            failures.append(f"{app_id} didn't show")
        time.sleep(0.5)
        return s

    def tell(s, line, answer):
        s.stdin.write(line + "\n")
        s.stdin.flush()
        if s.stdout.readline().strip() != answer:
            failures.append(f"the stub didn't say {answer!r} to {line!r}")

    def note(app_id, what):
        return f"wb-switcher-note {app_id} {what}" in text()

    try:
        # 1. Hung: marked; Close asks; Wait; End Program.
        s1 = stub("s1", "Editor")
        tell(s1, "hang 30000", "hanging")
        keys("-M", "alt", "-k", "F4", "-m", "alt")
        expect(lambda: "wb-not-responding s1" in text(), "the hung s1 wasn't marked", 5.0)
        expect(lambda: "wb-titlebar s1: Editor (not responding)" in text(),
               "s1's titlebar doesn't say it isn't responding")
        keys("-M", "alt", "-k", "F4", "-m", "alt")
        expect(lambda: "wb-confirm open not-responding s1" in text(),
               "Close on a window not responding didn't ask")
        keys("-k", "Escape")
        expect(lambda: "wb-confirm no" in text(), "Escape didn't answer Wait")
        time.sleep(0.3)
        if s1.poll() is not None:
            failures.append("Wait ended s1")
        # (this time its titlebar's close button, at the titlebar's right end)
        g = geom("s1")
        if g is None:
            failures.append("s1 isn't listed")
        else:
            x, y, w, h = g
            subprocess.run(["wlrctl", "pointer", "move", "-5000", "-5000"], env=cenv,
                           capture_output=True)
            subprocess.run(["wlrctl", "pointer", "move", str(x + w - 8), str(y - 8)],
                           env=cenv, capture_output=True)
            time.sleep(0.3)
            subprocess.run(["wlrctl", "pointer", "click", "left"], env=cenv, capture_output=True)
        expect(lambda: text().count("wb-confirm open not-responding s1") >= 2,
               "its titlebar's close button didn't ask")
        keys("-k", "Tab", "-s", "150", "-k", "Return")
        expect(lambda: "wb-confirm yes" in text(), "Tab, Return didn't answer End Program")
        expect(lambda: f"wb-kill {s1.pid} KILL" in text(),
               "End Program didn't end the hung program at once (SIGKILL)")
        expect(lambda: s1.poll() is not None, "s1 still runs after End Program")

        # 2. Answers again: unmarked, the card gone by itself.
        s2 = stub("s2", "Notes")
        tell(s2, "hang 5000", "hanging")
        t0 = time.time()
        keys("-M", "alt", "-k", "F4", "-m", "alt")
        expect(lambda: "wb-not-responding s2" in text(), "the hung s2 wasn't marked", 5.0)
        keys("-M", "alt", "-k", "F4", "-m", "alt")
        expect(lambda: "wb-confirm open not-responding s2" in text(), "Close on s2 didn't ask")
        expect(lambda: "wb-responding s2" in text(), "s2 answering again wasn't seen",
               max(1.0, 5.0 - (time.time() - t0)) + 4.0)
        expect(lambda: "wb-titlebar s2: Notes" in text().replace(
            "wb-titlebar s2: Notes (not responding)", ""), "s2's titlebar wasn't its own again")
        expect(lambda: "wb-confirm gone" in text(), "the card stayed after s2 answered")
        if s2.stdout.readline().strip() != "back":
            failures.append("s2 didn't come back")

        # 3. The switcher's notes.
        s3 = stub("s3", "Viewer")
        tell(s3, "ignore-term", "ignoring")
        hold = subprocess.Popen(
            ["wtype", "-M", "alt", "-k", "Tab", "-s", "800", "-k", "Delete", "-s", "3800",
             "-k", "Tab", "-s", "500", "-M", "shift", "-k", "Delete", "-m", "shift",
             "-s", "2800", "-k", "Delete", "-s", "1500", "-m", "alt"],
            env=cenv, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        kids.append(hold)
        expect(lambda: note("s2", "closing…"), "s2's row didn't say closing…", 3.0)
        expect(lambda: note("s2", "didn't close"), "s2's row didn't say it didn't close", 5.0)
        expect(lambda: note("s3", "ending…"), "s3's row didn't say ending…", 3.0)
        expect(lambda: f"wb-kill {s3.pid} TERM" in text(), "Shift+Delete didn't send SIGTERM")
        expect(lambda: note("s3", "didn't end"), "s3's row didn't say it didn't end", 4.0)
        expect(lambda: f"wb-kill {s3.pid} KILL" in text(), "Delete again didn't force s3", 4.0)
        expect(lambda: s3.poll() is not None, "s3 still runs")
        hold.wait(timeout=20)

        # 4. Focus pings too: hung, focused (a click, Focus), it's marked
        # without being closed; it answers again.
        s4 = stub("s4", "Player")
        tell(s4, "hang 3500", "hanging")
        ipc({"request": "action", "action": "Focus", "window": "app_id:s4"})
        expect(lambda: "wb-not-responding s4" in text(), "focus didn't find s4 hung", 4.0)
        if s4.stdout.readline().strip() != "back":
            failures.append("s4 didn't come back")
        expect(lambda: "wb-responding s4" in text(), "s4 answering again wasn't seen", 4.0)

        # 5. ClickToKill: Escape cancels; a click on a window's titlebar
        # ends its program.
        keys("-M", "ctrl", "-M", "alt", "-k", "Escape", "-m", "alt", "-m", "ctrl")
        expect(lambda: re.search(r"wb-pick start (X_cursor|crosshair)", text()),
               "Ctrl+Alt+Escape didn't start picking")
        keys("-k", "Escape")
        expect(lambda: "wb-click-to-kill: cancelled" in text(), "Escape didn't cancel ClickToKill")
        if s4.poll() is not None:
            failures.append("a cancelled ClickToKill ended s4")
        g = geom("s4")
        keys("-M", "ctrl", "-M", "alt", "-k", "Escape", "-m", "alt", "-m", "ctrl")
        expect(lambda: text().count("wb-pick start") >= 2, "ClickToKill didn't start again")
        if g is None:
            failures.append("s4 isn't listed")
        else:
            x, y, w, h = g
            subprocess.run(["wlrctl", "pointer", "move", "-5000", "-5000"], env=cenv,
                           capture_output=True)
            subprocess.run(["wlrctl", "pointer", "move", str(x + w // 2), str(y - 6)],
                           env=cenv, capture_output=True)
            time.sleep(0.3)
            subprocess.run(["wlrctl", "pointer", "click", "left"], env=cenv, capture_output=True)
            expect(lambda: "wb-click-to-kill s4" in text(), "a click didn't pick s4")
            expect(lambda: f"wb-kill {s4.pid} TERM" in text(), "s4's program wasn't sent an end")
            expect(lambda: s4.poll() is not None, "s4 still runs after ClickToKill")
        if proc.poll() is not None:
            failures.append(f"waybox exited (status {proc.returncode})")
    finally:
        for k in kids:
            if k.poll() is None:
                k.kill()
            k.wait()
        if proc.poll() is None:
            proc.send_signal(signal.SIGTERM)
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait()
        log.close()
    t = open(log_path).read()
    if any(s in t for s in ("Sanitizer", "runtime error")):
        failures.append("sanitizer output")
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        sys.stderr.write(t[-4000:])
        return 1
    print("integration stuck_window: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())
