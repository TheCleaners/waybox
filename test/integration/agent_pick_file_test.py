#!/usr/bin/env python3
"""Integration test: ui__pick_file through the portal's FileChooser, with a
stand-in portal (file_chooser_standin.py) on a private bus, a stand-in
compositor (agent_harness.py), and Waybox's own window played by a stand-in
(ui_provider_standin.py --stdin).

0. Waybox's window can't show the card: no chooser, said so.
1. Open: the card first, its window held as agent UI (UiRequest, open)
   before the portal is asked; the portal asked with the card as parent
   (parent_window, its exported handle); the title names the prompt and
   whom it's for; not modal; the filters passed. The file picked comes back
   as a path (a URI's escapes undone); the card closed, its process let go.
2. Save: SaveFile, the card told; the user cancelling comes back as
   cancelled.
3. The agent cancels: the portal's request and the card are closed.
4. The user closes the card: the portal's request is closed, cancelled.
5. The compositor refuses Waybox's window: nothing shown, said so.

Usage: agent_pick_file_test.py <hub> <compositor interface XML> <AgentUI1 XML>
"""
import json
import os
import queue
import shlex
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


def main():
    hub, xml, ui_xml = sys.argv[1:4]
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

        if line_starting("ready ") is None:
            print("SKIP: the portal stand-in didn't start", file=sys.stderr)
            return 77
        sysdir = os.path.join(work, "etc", "agents", "tools")
        os.makedirs(sysdir)
        with open(os.path.join(sysdir, "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nPreset=full\n[Tunables]\nCallTimeout=600 ms\n")
        # (Waybox's window, played by the stand-in; its commands through a file)
        builtin_log = os.path.join(work, "builtin.log")
        commands = os.path.join(work, "builtin.commands")
        open(commands, "w").close()
        builtin = os.path.join(work, "waybox-agent-ui")
        with open(builtin, "w") as f:
            f.write(f"#!/bin/sh\nexec {shlex.quote(sys.executable)} "
                    f"{shlex.quote(os.path.join(HERE, 'ui_provider_standin.py'))} --stdin "
                    f"{shlex.quote(ui_xml)} >> {shlex.quote(builtin_log)} 2>&1\n")
        os.chmod(builtin, 0o755)
        h = Harness(hub, work, xml, agent_ui=True,
                    env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "WAYBOX_AGENT_UI": builtin,
                               "UI_STANDIN_COMMANDS": commands})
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

        def command(line):
            with open(commands, "a") as f:
                f.write(line + "\n")

        def builtin_lines(prefix):
            try:
                with open(builtin_log) as f:
                    return [l.split(" ", 2)[1:] for l in f.read().splitlines() if l.startswith(prefix + " ")]
            except OSError:
                return []

        def held():
            """(Waybox's window's UiRequests: (pid, open))"""
            return [(u[1], u[2]) for u in h.ui_requests if u[0] == "org.waybox.AgentUI"]

        # 0
        command("cardfail")
        r = call("ui__pick_file", {"prompt": "Any"})
        ans = a.answer(r, timeout=10) or {}
        if "no file chooser shown" not in json.dumps(ans) or line_starting("open ", timeout=1) is not None:
            failures.append(f"no card: {json.dumps(ans)[:300]}")
        # 1
        r = call("ui__pick_file", {"prompt": "The photo to crop", "filters": ["*.png", "*.jpg"]})
        shown = line_starting("open ")
        cards = builtin_lines("card")
        if shown is None:
            failures.append(f"open: the portal wasn't asked; {h.hub_log()[-800:]}")
        elif not cards:
            failures.append("open: no card")
        else:
            _, request, rest = shown.split(" ", 2)
            info = json.loads(rest)
            cid, args = cards[-1]
            prompt, opts = json.loads(args)
            if prompt != "The photo to crop" or opts.get("from") != "an assistant" or opts.get("save"):
                failures.append(f"open: the card: {args}")
            # (the hold came first: the card, then the portal, only once it's answered)
            if not held() or held()[-1][1] is not True:
                failures.append(f"open: Waybox's window as told: {held()}")
            if info["parent"] != f"wayland:standin-{cid}":
                failures.append(f"open: the chooser's parent: {info['parent']}")
            if info["title"] != "The photo to crop — for an assistant":
                failures.append(f"open: the title: {info['title']}")
            if info["modal"] is not False or info["filters"] != [["*.png, *.jpg", [[0, "*.png"], [0, "*.jpg"]]]]:
                failures.append(f"open: modal and filters: {info}")
            respond(request, 0, "file:///home/someone/My%20Photo.png")
            ans = a.answer(r, timeout=10) or {}
            got = ans.get("result", {}).get("structuredContent", {})
            if got != {"path": "/home/someone/My Photo.png"}:
                failures.append(f"open: the answer: {json.dumps(ans)[:300]}")
            if not wait(lambda: [cid] in builtin_lines("closecard")):
                failures.append("open: the card wasn't closed")
            if not wait(lambda: held()[-1:] and held()[-1][1] is False):
                failures.append(f"open: Waybox's window wasn't let go: {held()}")
        # 2
        r = call("ui__pick_file", {"prompt": "Where to save", "save": True})
        shown = line_starting("save ")
        if shown is None:
            failures.append("save: SaveFile wasn't asked")
        else:
            if not json.loads(builtin_lines("card")[-1][1])[1].get("save"):
                failures.append("save: the card wasn't told")
            respond(shown.split()[1], 1)
            got = (a.answer(r, timeout=10) or {}).get("result", {}).get("structuredContent", {})
            if got != {"cancelled": True}:
                failures.append(f"save: cancelled: {got}")
        # 3
        r = call("ui__pick_file", {"prompt": "Any"})
        shown = line_starting("open ")
        if shown is None:
            failures.append("agent cancels: not asked")
        else:
            cid = builtin_lines("card")[-1][0]
            time.sleep(0.2)
            a.cancel(r)
            if line_starting(f"closed {shown.split()[1]}") is None:
                failures.append("agent cancels: the portal's request wasn't closed")
            if not wait(lambda: [cid] in builtin_lines("closecard")):
                failures.append("agent cancels: the card wasn't closed")
        # 4
        r = call("ui__pick_file", {"prompt": "Any"})
        shown = line_starting("open ")
        if shown is None:
            failures.append("user closes the card: not asked")
        else:
            cid = builtin_lines("card")[-1][0]
            command(f"cardclosed {cid}")
            if line_starting(f"closed {shown.split()[1]}") is None:
                failures.append("user closes the card: the portal's request wasn't closed")
            got = (a.answer(r, timeout=10) or {}).get("result", {}).get("structuredContent", {})
            if got != {"cancelled": True}:
                failures.append(f"user closes the card: {got}")
        # 5
        wait(lambda: held()[-1:] and held()[-1][1] is False)
        h.ui_refuse = True
        n = len(builtin_lines("card"))
        r = call("ui__pick_file", {"prompt": "Any"})
        ans = a.answer(r, timeout=10) or {}
        h.ui_refuse = False
        if "compositor didn't take" not in json.dumps(ans) or line_starting("open ", timeout=1) is not None \
                or len(builtin_lines("card")) != n:
            failures.append(f"refused: {json.dumps(ans)[:300]}")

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
