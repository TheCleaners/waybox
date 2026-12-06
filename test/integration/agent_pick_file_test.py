#!/usr/bin/env python3
"""Integration test: ui__pick_file through the portal's FileChooser, with a
stand-in portal (file_chooser_standin.py) on a private bus and a stand-in
compositor (agent_harness.py). The stand-in also owns the backend that the
test's portals.conf names, so its process is the chooser's.

1. Open: the compositor is told the chooser's process and its title
   (UiRequest, open) before the portal is asked; the title names the prompt and whom it's
   for; not modal; the filters passed. The file picked comes back as a path
   (a URI's escapes undone), and the process is let go.
2. Save: SaveFile; the user cancelling comes back as cancelled.
3. The agent cancels: the portal's request is closed and the process let go.
4. The compositor refuses the process: nothing shown, said so.
5. portals.conf says none: said so, nothing asked.

Usage: agent_pick_file_test.py <hub> <compositor interface XML>
"""
import json
import os
import queue
import shutil
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)
import wbtest

HERE = os.path.dirname(os.path.abspath(__file__))
HOLD = "org.freedesktop.portal.FileChooser/"


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-pickfile-", dir="/tmp")
    h = None
    portal = None
    try:
        bus, address = wbtest.private_bus(work)
        env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
        portal = subprocess.Popen([sys.executable, os.path.join(HERE, "file_chooser_standin.py")],
                                  env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        lines = queue.Queue()
        threading.Thread(target=lambda: [lines.put(l.rstrip("\n")) for l in portal.stdout],
                         daemon=True).start()

        def line_starting(prefix, timeout=8):
            end = time.time() + timeout
            while time.time() < end:
                try:
                    ln = lines.get(timeout=max(end - time.time(), 0.01))
                except queue.Empty:
                    break
                if ln.startswith(prefix):
                    return ln
            return None

        ready = line_starting("ready ")
        if ready is None:
            print("SKIP: the portal stand-in didn't start", file=sys.stderr)
            return 77
        pid = int(ready.split()[1])
        portals = os.path.join(work, "portals")
        os.makedirs(portals)
        with open(os.path.join(portals, "standin.portal"), "w") as f:
            f.write("[portal]\nDBusName=org.freedesktop.impl.portal.desktop.standin\n"
                    "Interfaces=org.freedesktop.impl.portal.FileChooser;\n")
        conf_dir = os.path.join(work, "config", "xdg-desktop-portal")
        os.makedirs(conf_dir)

        def conf(text):
            with open(os.path.join(conf_dir, "waybox-portals.conf"), "w") as f:
                f.write(text)

        conf("[preferred]\ndefault=gtk\norg.freedesktop.impl.portal.FileChooser=standin\n")
        sysdir = os.path.join(work, "etc", "agents", "tools")
        os.makedirs(sysdir)
        with open(os.path.join(sysdir, "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nPreset=full\n[Tunables]\nCallTimeout=600 ms\n")
        h = Harness(hub, work, xml, agent_ui=True,
                    env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "XDG_DESKTOP_PORTAL_DIR": portals,
                               "XDG_CURRENT_DESKTOP": "Waybox"})
        a = h.agent()
        failures = []
        rid = iter(range(1, 100000))

        def call(name, args):
            r = next(rid)
            a.call(r, name, args)
            return r

        def wait(cond, timeout=8):
            end = time.time() + timeout
            while time.time() < end:
                if cond():
                    return True
                time.sleep(0.05)
            return cond()

        def respond(request, code, uri=""):
            portal.stdin.write(f"respond {request} {code} {uri}\n")
            portal.stdin.flush()

        def held():
            """(the chooser's UiRequests, one name per pick: (pid, open))"""
            return [(u[1], u[2]) for u in h.ui_requests if u[0].startswith(HOLD)]

        # 1
        r = call("ui__pick_file", {"prompt": "The photo to crop", "filters": ["*.png", "*.jpg"]})
        shown = line_starting("open ")
        if shown is None:
            failures.append(f"open: the portal wasn't asked; {h.hub_log()[-800:]}")
        else:
            _, request, rest = shown.split(" ", 2)
            info = json.loads(rest)
            # (the hold came first: the portal is asked only once it's answered)
            if held() != [(pid, True)]:
                failures.append(f"open: the chooser's process as told: {held()}")
            if info["title"] != "The photo to crop — for an assistant":
                failures.append(f"open: the title: {info['title']}")
            # (only the window with that title: the chooser draws others' dialogs too)
            titles = [t for c, t in h.ui_titles.items() if c.startswith(HOLD)]
            if titles != [info["title"]]:
                failures.append(f"open: the title the compositor was told: {titles}")
            if info["modal"] is not False or info["filters"] != [["*.png, *.jpg", [[0, "*.png"], [0, "*.jpg"]]]]:
                failures.append(f"open: modal and filters: {info}")
            respond(request, 0, "file:///home/someone/My%20Photo.png")
            ans = a.answer(r, timeout=10) or {}
            got = ans.get("result", {}).get("structuredContent", {})
            if got != {"path": "/home/someone/My Photo.png"}:
                failures.append(f"open: the answer: {json.dumps(ans)[:300]}")
            if not wait(lambda: held()[-1:] == [(pid, False)]):
                failures.append(f"open: the process wasn't let go: {held()}")
        # 2
        r = call("ui__pick_file", {"prompt": "Where to save", "save": True})
        shown = line_starting("save ")
        if shown is None:
            failures.append("save: SaveFile wasn't asked")
        else:
            respond(shown.split()[1], 1)
            got = (a.answer(r, timeout=10) or {}).get("result", {}).get("structuredContent", {})
            if got != {"cancelled": True}:
                failures.append(f"save: cancelled: {got}")
        # 3
        if not wait(lambda: held()[-1:] == [(pid, False)]):
            failures.append(f"save: the process wasn't let go: {held()}")
        before = len(held())
        r = call("ui__pick_file", {"prompt": "Any"})
        shown = line_starting("open ")
        if shown is None:
            failures.append("agent cancels: not asked")
        else:
            time.sleep(0.2)
            a.cancel(r)
            if line_starting(f"closed {shown.split()[1]}") is None:
                failures.append("agent cancels: the portal's request wasn't closed")
            if not wait(lambda: held()[before:] == [(pid, True), (pid, False)]):
                failures.append(f"agent cancels: the process wasn't let go: {held()[before:]}")
        # 4
        h.ui_refuse = True
        r = call("ui__pick_file", {"prompt": "Any"})
        ans = a.answer(r, timeout=10) or {}
        h.ui_refuse = False
        if "compositor didn't take" not in json.dumps(ans) or line_starting("open ", timeout=1) is not None:
            failures.append(f"refused: {json.dumps(ans)[:300]}")
        # 5
        conf("[preferred]\ndefault=gtk\norg.freedesktop.impl.portal.FileChooser=none\n")
        before = len(held())
        r = call("ui__pick_file", {"prompt": "Any"})
        ans = a.answer(r, timeout=10) or {}
        if "no file chooser" not in json.dumps(ans) or len(held()) != before:
            failures.append(f"none: {json.dumps(ans)[:300]}")

        if failures:
            for f in failures:
                print("FAIL:", f, file=sys.stderr)
            print(h.hub_log()[-3000:], file=sys.stderr)
            return 1
        print("ok")
        return 0
    finally:
        if h is not None:
            h.stop()
        if portal is not None:
            portal.stdin.close()
            try:
                portal.wait(timeout=5)
            except subprocess.TimeoutExpired:
                portal.kill()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
