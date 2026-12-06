#!/usr/bin/env python3
"""Integration test: Waybox's side of Agent UI (UiRequest). A headless
Waybox, agent tools on, with a stand-in hub (agent_hub_standin.py) that
calls UiRequest for the processes the test names:

1. A plain window opens, focused.
2. A process the hub said has a request open (UiRequest, open) opens a
   window: agent UI. Not focused, placed beside the focused window (not
   over it), logged as agent UI.
3. A click on it during its input pause is ignored; after the pause, a
   click reaches it and focuses it.
4. Another process's window, meanwhile, opens as ever (focused).
5. Its request closed (open false): its next window opens as ever.
6. UiRequest for a process that isn't there: refused.
6b. A title in UiRequest (as hubs once passed, for the portal's chooser)
   decides nothing: every window of the process is agent UI, whatever its
   title. (A chooser is agent UI by attaching to agent UI: see
   agent_ui_builtin_test.py.)
7. An X11 window (Xwayland) from such a process is agent UI too, by its
   process as the X server knows it (skipped without Xwayland or
   python-xlib, or where the X server doesn't say: FreeBSD).

Usage: agent_ui_window_test.py <waybox> <activate_client> <vpointer_client>
"""
import os
import queue
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))


class Client:
    def __init__(self, argv, env):
        self.proc = subprocess.Popen(argv, env=env, text=True, stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        self.lines = queue.Queue()
        threading.Thread(target=lambda: [self.lines.put(l.strip()) for l in self.proc.stdout],
                         daemon=True).start()

    def wait_for(self, want, timeout=8.0):
        end = time.time() + timeout
        while time.time() < end:
            try:
                if self.lines.get(timeout=max(0.01, end - time.time())) == want:
                    return True
            except queue.Empty:
                break
        return False

    def send(self, text):
        self.proc.stdin.write(text + "\n")
        self.proc.stdin.flush()

    def stop(self):
        if self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()


def main():
    waybox, activate, vpointer = sys.argv[1:4]
    try:
        import gi
        gi.require_version("Gio", "2.0")
    except (ImportError, ValueError):
        print("SKIP: no Python GObject bindings", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-agentuiwin-", dir="/tmp")
    out = os.path.join(work, "hub.out")
    cmds = os.path.join(work, "ui.cmds")
    open(out, "w").close()
    open(cmds, "w").close()
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    tools = os.path.join(work, "config", "agents", "tools")
    os.makedirs(tools)
    with open(os.path.join(tools, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", LANG="C", LC_ALL="C",
               XDG_RUNTIME_DIR=run, XDG_CONFIG_HOME=os.path.join(work, "config"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(work, "data-dirs"),
               WB_RC_XML="", WB_MENU_XML="", STANDIN_OUT=out, STANDIN_UI_CMDS=cmds,
               WAYBOX_AGENT_HUB=f"{sys.executable} {os.path.join(HERE, 'agent_hub_standin.py')}")
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
        env.pop(k, None)
    logpath = os.path.join(work, "waybox.log")
    log = open(logpath, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    failures = []
    clients = []

    def text():
        with open(logpath, errors="replace") as f:
            return f.read()

    def hub():
        with open(out) as f:
            return f.read()

    def wait(pred, timeout=8.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def ui(line):
        with open(cmds, "a") as f:
            f.write(line + "\n")

    def geom(app):
        m = re.findall(r"wb-geom mapped (\d+)x(\d+)\+(-?\d+)\+(-?\d+) " + app + r"\b", text())
        return tuple(map(int, m[-1])) if m else None

    def focused_on(app):
        return text().count(f"Keyboard focus is now on surface: {app}")

    try:
        sock = None
        for _ in range(100):
            time.sleep(0.05)
            s = [n for n in os.listdir(run) if n.startswith("wayland-") and not n.endswith(".lock")]
            if s:
                sock = s[0]
                break
        if sock is None:
            print("SKIP: headless backend did not bring up a display", file=sys.stderr)
            return SKIP
        cenv = dict(env, WAYLAND_DISPLAY=sock)
        if not wait(lambda: "capture-error" in hub()):
            failures.append(f"the stand-in hub didn't connect: {hub()}")
        # 1
        plain = Client([activate, "plain"], cenv)
        clients.append(plain)
        if not plain.wait_for("configured") or not wait(lambda: focused_on("plain") >= 1):
            failures.append("the plain window didn't open focused")
        # 2: (started paused: the hub says so before its window can map)
        agent = Client(["sh", "-c", f'read go; exec "{activate}" agentui'], cenv)
        clients.append(agent)
        ui(f"open {agent.proc.pid} 2000")
        if not wait(lambda: f"ui-request open {agent.proc.pid} ok" in hub()):
            failures.append(f"UiRequest: {hub()}")
        agent.send("go")
        if not agent.wait_for("configured"):
            failures.append("the agent UI window never showed")
        if not wait(lambda: "wb-agent-ui window agentui" in text() and geom("agentui") is not None):
            failures.append("the window wasn't taken for agent UI")
        time.sleep(0.2)
        if focused_on("agentui"):
            failures.append("agent UI took the keyboard as it appeared")
        a, p = geom("agentui"), geom("plain")
        if a and p and not (a[2] >= p[2] + p[0] or a[2] + a[0] <= p[2] or
                            a[3] >= p[3] + p[1] or a[3] + a[1] <= p[3]):
            failures.append(f"agent UI opened over the focused window: {a} over {p}")
        # 3: a click during the pause ignored; after it, taken
        if a:
            ptr = Client([vpointer], cenv)
            clients.append(ptr)
            ptr.send("move -10000 -10000")
            ptr.send(f"move {a[2] + a[0] // 2} {a[3] + a[1] // 2}")
            time.sleep(0.2)
            ptr.send("press")
            ptr.send("release")
            if not wait(lambda: "wb-agent-ui input paused: a press ignored (agentui)" in text(), 3):
                failures.append("a click on agent UI during its pause wasn't ignored")
            if focused_on("agentui"):
                failures.append("a click during the pause focused agent UI")
            time.sleep(2.0)
            ptr.send("press")
            ptr.send("release")
            if not wait(lambda: focused_on("agentui") >= 1, 3):
                failures.append("a click after the pause didn't reach agent UI")
        # 4: another process meanwhile: as ever
        other = Client([activate, "otherapp"], cenv)
        clients.append(other)
        other.wait_for("configured")
        if not wait(lambda: focused_on("otherapp") >= 1) or "wb-agent-ui window otherapp" in text():
            failures.append("another program's window was taken for agent UI")
        # 5: closed: its next window as ever (same process: an exec)
        ui(f"close {agent.proc.pid}")
        if not wait(lambda: f"ui-request close {agent.proc.pid} ok" in hub()):
            failures.append("UiRequest close")
        later = Client(["sh", "-c", f'read go; exec "{activate}" laterapp'], cenv)
        clients.append(later)
        ui(f"open {later.proc.pid}")
        wait(lambda: f"ui-request open {later.proc.pid} ok" in hub())
        ui(f"close {later.proc.pid}")
        wait(lambda: f"ui-request close {later.proc.pid} ok" in hub())
        later.send("go")
        later.wait_for("configured")
        if not wait(lambda: focused_on("laterapp") >= 1) or "wb-agent-ui window laterapp" in text():
            failures.append("a window after its request closed was taken for agent UI")
        # 6
        ui("open 999999")
        if not wait(lambda: "ui-request open 999999 org.freedesktop.DBus.Error.InvalidArgs" in hub()):
            failures.append(f"UiRequest for no process: {hub()[-300:]}")
        # 6b
        for app, title, agent_ui in (("otherdialog", "Open File", True), ("pickdialog", "Pick", True)):
            c = Client(["sh", "-c", f'read go; exec "{activate}" {app}'], dict(cenv, ACTIVATE_TITLE=title))
            clients.append(c)
            ui(f"open {c.proc.pid} 300 Pick")
            wait(lambda: f"ui-request open {c.proc.pid} ok" in hub())
            c.send("go")
            c.wait_for("configured")
            time.sleep(0.3)
            if (f"wb-agent-ui window {app}" in text()) != agent_ui:
                failures.append(f"a titled UiRequest: {title!r}'s window agent UI: {not agent_ui}")
            ui(f"close {c.proc.pid}")
            wait(lambda: f"ui-request close {c.proc.pid} ok" in hub())
        # 7
        m = re.search(r"Xwayland on DISPLAY=(:\d+)", text())
        try:
            import Xlib  # noqa: F401
            have_xlib = True
        except ImportError:
            have_xlib = False
        if m and have_xlib and sys.platform.startswith("linux"):
            xenv = dict(env, DISPLAY=m.group(1))
            x11 = Client(["sh", "-c", f'read go; exec "{sys.executable}" "{os.path.join(HERE, "x11_client.py")}"'],
                         xenv)
            clients.append(x11)
            ui(f"open {x11.proc.pid} 2000")
            wait(lambda: f"ui-request open {x11.proc.pid} ok" in hub())
            x11.send("go")
            x11.send("window agentx 300 200 4040a0")
            if not x11.wait_for("mapped agentx", 15):
                failures.append("the X11 window never mapped")
            elif not wait(lambda: "wb-agent-ui window agentx" in text(), 5):
                failures.append("an X11 window from a UI provider's process wasn't agent UI")
            elif focused_on("agentx"):
                failures.append("an X11 agent UI window took the keyboard")
            ui(f"close {x11.proc.pid}")
        else:
            print("note: X11 step skipped (no Xwayland or python-xlib)", file=sys.stderr)
    finally:
        for c in clients:
            c.stop()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=10)
            except subprocess.TimeoutExpired:
                proc.kill()
        log.close()
    if failures:
        print(text()[-3000:], file=sys.stderr)
        print(hub()[-1000:], file=sys.stderr)
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
