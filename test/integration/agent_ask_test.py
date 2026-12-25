#!/usr/bin/env python3
"""Integration test: consent questions drawn by Waybox (the compositor
interface's Ask; doc/agent-tools.md, "Consent"), answered by physical
input only.

Waybox runs on the X11 backend inside Xvfb, so keys sent through XTEST
reach it as a real keyboard's; a stand-in hub (agent_ask_standin.py) asks.
1. Deny is the default: Enter denies; keys within InputPause do nothing;
2. once, the session, a set time (with "until" about TimedGrant away);
3. a virtual keyboard (wtype) can't answer; Escape denies;
3b. a layer surface that takes the keyboard (exclusive, overlay) opened
   meanwhile gets no key, and Enter still answers;
4. a question withdrawn (CloseQuestion): gone, no answer;
5. questions queue, one shown at a time;
6. busy (a fullscreen window focused): questions wait (Busy true), and
   show when it ends (Busy false);
7. confirmations (Confirm, kind "level"): Keep As Is is the default
   (Enter: no); Right then Enter: yes; a binding's (kind "binding"),
   Escape: no; a sandboxed app's (kind "portal"): Enter no, Right then
   Enter yes; a kind this version doesn't draw: refused;
7b. the stop key (Super+Escape): AssistantsStopped, Stopped; the
   question up closed with no answer; pressed again: the resume card
   (Stay Stopped the default: still stopped); the indicator shows the
   stop, and clicking it asks again; Resume: Resumed, the indicator gone;
8. answered: the outcome shown briefly ("Kept as is", "Allowed",
   "Allowed once"), then gone, the next question after it;
9. the screen locked: the question and a waiting confirmation closed,
   denied, "closed": "locked"; one showing its answer isn't answered
   again.

Skips (exit 77) without Xvfb, python3-xlib or the Python GObject bindings.

Usage: agent_ask_test.py <waybox> <lock_client> <dialog_client> <vpointer_client>
                         <input_client>
"""
import json
import queue
import re
import os
import shutil
import socket
import signal
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
HERE = os.path.dirname(os.path.abspath(__file__))
QUESTION = {"profile": "trusted", "label": "laptop", "agent_claim": "Claude Code",
            "provider": "Waybox", "provider_id": "org.waybox.Waybox", "tool": "close_window",
            "sensitivity": "destroy", "summary": ["window: \"wb-1\""], "arguments": "window: \"wb-1\"",
            "digest": "sha256:x", "scopes": ["once", "session", "timed"], "timed_for": 900,
            "input_pause_ms": 300}
EVERYTHING = ["Provider: Echo (org.example.Echo)", "All that assistants get of t0:"] + \
             [f'  "line {i}": "{"word " * (i % 4)}"' for i in range(120)]
CHANGE = {"kind": "level", "title": "Allow assistants more?",
          "lines": ["[Levels] destroy=ask   (now: unset)"], "digest": "sha256:y", "input_pause_ms": 300}


def ipc(runtime, display, request):
    """A request on the test Waybox's control socket, its answer."""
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
    waybox, lock_client, dialog_client, vpointer_client, input_client = sys.argv[1:6]
    if shutil.which("Xvfb") is None:
        print("SKIP: Xvfb not found", file=sys.stderr)
        return SKIP
    try:
        from Xlib import X, XK, display as xdisplay
        from Xlib.ext import xtest
        import gi
        gi.require_version("Gio", "2.0")
    except (ImportError, ValueError):
        print("SKIP: python3-xlib or the GObject bindings not found", file=sys.stderr)
        return SKIP
    work = tempfile.mkdtemp(prefix="waybox-ask-", dir="/tmp")
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    tools = os.path.join(work, "config", "agents", "tools")
    os.makedirs(tools)
    # (only the window menu's key: no other settings)
    os.makedirs(os.path.join(work, "config", "waybox"), exist_ok=True)
    with open(os.path.join(work, "config", "waybox", "rc.xml"), "w") as f:
        f.write('<openbox_config xmlns="http://openbox.org/3.4/rc"><keyboard>'
                '<keybind key="A-space"><action name="ShowMenu"><menu>client-menu</menu>'
                '</action></keybind>'
                f'<keybind key="F9"><action name="Execute"><command>touch {work}/shortcut-ran</command>'
                '</action></keybind>'
                '<keybind key="F8"><action name="Exit"/></keybind></keyboard><mouse><context name="Root">'
                '<mousebind button="Left" action="Press"><action name="Execute">'
                f'<command>touch {work}/desktop-clicked</command></action></mousebind>'
                '</context></mouse></openbox_config>\n')
    with open(os.path.join(tools, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    cmd = os.path.join(work, "cmd")
    out = os.path.join(work, "out")
    open(cmd, "w").close()
    open(out, "w").close()

    xvfb, x_display = wbtest.start_xvfb(["-screen", "0", "1600x1000x24", "-nolisten", "tcp",
                                         "-noreset"], stdout=subprocess.DEVNULL,
                                        stderr=subprocess.DEVNULL)
    d = None
    for _ in range(30):
        try:
            d = xdisplay.Display(x_display)
            break
        except Exception:
            time.sleep(0.1)
    if d is None:
        wbtest.stop_xvfb(xvfb)
        print("SKIP: could not connect to Xvfb", file=sys.stderr)
        return SKIP
    for atom in ("WM_PROTOCOLS", "WM_DELETE_WINDOW", "_NET_WM_NAME", "UTF8_STRING", "_NET_WM_PID"):
        d.intern_atom(atom)
    d.sync()

    env = dict(os.environ, DISPLAY=x_display, WLR_BACKENDS="x11", WLR_RENDERER="pixman", WAYBOX_TEST_TOUCH="1",
               WLR_X11_OUTPUTS="1", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(work, "config"),
               XDG_CONFIG_DIRS=os.path.join(work, "etc"),
               XDG_DATA_HOME=os.path.join(work, "data"),
               WB_RC_XML="", WB_MENU_XML="", STANDIN_CMD=cmd, STANDIN_OUT=out,
               WAYBOX_AGENT_HUB=f"{sys.executable} {os.path.join(HERE, 'agent_ask_standin.py')}")
    for k in ("WAYLAND_DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    failures = []
    procs = []

    def text():
        if not log.closed:
            log.flush()
        with open(log_path, errors="replace") as f:
            return f.read()

    def events():
        with open(out) as f:
            return [l.rstrip("\n") for l in f]

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.03)
        return pred()

    asked = [0]

    def ask(**over):
        q = dict(QUESTION, **over)
        n = len([e for e in events() if e.startswith("asked ")])
        with open(cmd, "a") as f:
            f.write(json.dumps({"ask": q}) + "\n")
        wait_for(lambda: len([e for e in events() if e.startswith("asked ")]) > n)
        qid = int([e for e in events() if e.startswith("asked ")][-1].split()[1])
        asked[0] = qid
        return qid

    def confirm(**over):
        n = len([e for e in events() if e.startswith("asked ") or e == "refused"])
        with open(cmd, "a") as f:
            f.write(json.dumps({"confirm": dict(CHANGE, **over)}) + "\n")
        wait_for(lambda: len([e for e in events() if e.startswith("asked ") or e == "refused"]) > n)
        last = [e for e in events() if e.startswith("asked ") or e == "refused"][-1]
        return None if last == "refused" else int(last.split()[1])

    def confirmed_of(qid, timeout=5.0):
        found = []

        def has():
            found[:] = [e for e in events() if e.startswith(f"confirmed {qid} ")]
            return bool(found)
        wait_for(has, timeout)
        if not found:
            return None, None
        parts = found[0].split(" ", 3)
        return parts[2], json.loads(parts[3])

    def combo(mod, name):
        mc = d.keysym_to_keycode(XK.string_to_keysym(mod))
        kc = d.keysym_to_keycode(XK.string_to_keysym(name))
        xtest.fake_input(d, X.KeyPress, mc)
        xtest.fake_input(d, X.KeyPress, kc)
        xtest.fake_input(d, X.KeyRelease, kc)
        xtest.fake_input(d, X.KeyRelease, mc)
        d.sync()
        time.sleep(0.1)

    def answer_of(qid, timeout=5.0):
        found = []

        def has():
            found[:] = [e for e in events() if e.startswith(f"answered {qid} ")]
            return bool(found)
        wait_for(has, timeout)
        if not found:
            return None, None
        parts = found[0].split(" ", 3)
        return parts[2], json.loads(parts[3])

    def shown(qid, timeout=5.0):
        # (on the screen: its input pause started; after its last opening)
        return wait_for(lambda: text().rfind(f"wb-ask seen {qid}\n") > text().rfind(f"wb-ask open {qid} ") >= 0,
                        timeout)

    def settle(pause):
        """A card just opened is on the screen (its input pause starts there, not as it's laid
        out), then `pause` s for the pause to pass. With no new card: only the wait."""
        wait_for(lambda: text().rfind("wb-ask seen ") > text().rfind("wb-ask open ") or
                 "wb-ask open " not in text(), 3)
        time.sleep(pause)

    # Keys as a real keyboard's (XTEST into Waybox's X window).
    def key(name):
        code = d.keysym_to_keycode(XK.string_to_keysym(name))
        xtest.fake_input(d, X.KeyPress, code)
        xtest.fake_input(d, X.KeyRelease, code)
        d.sync()
        time.sleep(0.08)

    try:
        if not wait_for(lambda: "ready" in events()):
            failures.append("the stand-in hub didn't connect")
            return 1
        root = d.screen().root
        wins = root.query_tree().children
        if wins:
            w = wins[-1]
            g = w.get_geometry()
            xtest.fake_input(d, X.MotionNotify, x=g.x + g.width // 2, y=g.y + g.height // 2)
            w.set_input_focus(X.RevertToParent, X.CurrentTime)
            d.sync()
        sock = next(n for n in os.listdir(run) if n.startswith("wayland-") and not n.endswith(".lock"))
        wenv = dict(env, WAYLAND_DISPLAY=sock)
        wenv.pop("DISPLAY", None)
        # 1
        q = ask()
        if not shown(q):
            failures.append("the question wasn't shown")
        elif f"wb-ask queued {q} lines=1 scopes=3" not in text():
            failures.append("the question's summary and scopes didn't come through")
        key("Return")  # (within InputPause: nothing)
        time.sleep(0.1)
        if answer_of(q, 0.1)[0] is not None:
            failures.append("a key within InputPause answered")
        settle(0.4)
        key("Return")
        if answer_of(q)[0] != "deny":
            failures.append(f"Enter by default: {answer_of(q)}")
        # 2
        for presses, want in ((1, "once"), (2, "session"), (3, "timed")):
            q = ask()
            shown(q)
            settle(0.45)
            for _ in range(presses):
                key("Right")
            key("Return")
            a, det = answer_of(q)
            if a != want:
                failures.append(f"{presses} Right then Enter: {a} (wanted {want})")
            if want == "timed" and not (det and abs(det.get("until", 0) - (time.time() + 900)) < 30):
                failures.append(f"a timed answer's until: {det}")
        # 3
        q = ask()
        shown(q)
        settle(0.45)
        if shutil.which("wtype"):
            subprocess.run(["wtype", "-k", "Return"], env=wenv, capture_output=True, timeout=10)
            settle(0.4)
            if answer_of(q, 0.2)[0] is not None:
                failures.append("a virtual keyboard answered the question")
        key("Escape")
        if answer_of(q)[0] != "deny":
            failures.append("Escape didn't deny")
        # 3b
        q = ask()
        shown(q)
        layer = subprocess.Popen([input_client], env=wenv, stdin=subprocess.PIPE,
                                 stdout=subprocess.PIPE, text=True)
        layer.stdin.write("layer over 3 1 200 100\n")
        layer.stdin.flush()
        opened = []
        for line in layer.stdout:
            opened.append(line.strip())
            if line.strip() == "ok":
                break
        settle(0.45)
        key("a")
        key("Return")
        if answer_of(q)[0] != "deny":
            failures.append(f"a layer surface over it, Enter: {answer_of(q)}")
        got = opened + layer.communicate(timeout=5)[0].split("\n")
        if "kenter over" not in got or any(" down" in l for l in got):
            failures.append(f"a question up, the layer surface got: {got}")
        # 4
        q = ask()
        shown(q)
        with open(cmd, "a") as f:
            f.write(json.dumps({"close": q}) + "\n")
        if not wait_for(lambda: f"wb-ask withdrawn {q}" in text()) or answer_of(q, 0.3)[0] is not None:
            failures.append("a withdrawn question")
        # 5
        q1, q2 = ask(), ask()
        shown(q1)
        if f"wb-ask open {q2} " in text():
            failures.append("two questions shown at once")
        settle(0.45)
        key("Escape")
        if not shown(q2):
            failures.append("the next question didn't follow")
        settle(0.45)
        key("Escape")
        answer_of(q2)
        # 6
        if shutil.which("foot"):
            foot = subprocess.Popen(["foot", "-F", "-e", "sleep", "30"], env=wenv,
                                    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            procs.append(foot)
            if not wait_for(lambda: "changed Busy=True" in events(), 10):
                failures.append("a fullscreen window focused: not busy")
            q = ask()
            settle(0.6)
            if f"wb-ask open {q} " in text():
                failures.append("a question shown over a fullscreen window")
            foot.kill()
            foot.wait()
            if not wait_for(lambda: "changed Busy=False" in events(), 10):
                failures.append("the fullscreen window gone: still busy")
            if not shown(q):
                failures.append("the held question didn't show after")
            settle(0.45)
            key("Escape")
            answer_of(q)
        # 7
        c = confirm()
        if c is None or not shown(c):
            failures.append(f"a confirmation wasn't shown: {c}")
        settle(0.45)
        key("Return")
        if confirmed_of(c)[0] != "no":
            failures.append(f"a confirmation's default: {confirmed_of(c)}")
        c_no = c
        c = confirm()
        shown(c)
        settle(0.45)
        key("Right")
        key("Return")
        if confirmed_of(c)[0] != "yes":
            failures.append(f"a confirmation allowed: {confirmed_of(c)}")
        if confirm(kind="telepathy") is not None:
            failures.append("a kind this version doesn't draw wasn't refused")
        # (a binding's: drawn as one; Escape keeps it unmade)
        bc = confirm(kind="binding", lines=["Profile: trusted", "Label: laptop"])
        if bc is None or not wait_for(lambda: f"wb-ask open {bc} confirm binding" in text()):
            failures.append(f"a binding's confirmation wasn't shown: {bc}")
        settle(0.45)
        key("Escape")
        if confirmed_of(bc)[0] != "no":
            failures.append(f"a binding's confirmation, Escape: {confirmed_of(bc)}")
        wait_for(lambda: f"wb-ask done {bc}" in text(), 5)
        # (a sandboxed app's, through the Agent portal: drawn as one, a
        # program's ask; Enter denies; Right then Enter allows)
        for want, role in (("no", "agent"), ("yes", "agent"), ("yes", "provider")):
            ac = confirm(kind="portal", app_id="org.example.Agent", app_name="Example", role=role,
                         remember=True, by_program=True, can_mute=False,
                         lines=["App: Example (org.example.Agent)", "Profile: safe"])
            if ac is None or not wait_for(lambda: f"wb-ask open {ac} confirm portal {role}" in text()):
                failures.append(f"a portal's confirmation wasn't shown: {ac}")
            settle(0.45)
            if want == "yes":
                key("Right")
            key("Return")
            if confirmed_of(ac)[0] != want:
                failures.append(f"a portal's confirmation, {want}: {confirmed_of(ac)}")
            wait_for(lambda: f"wb-ask done {ac}" in text(), 5)
        # (a provider's: drawn as one, its arguments in the well; Escape: not approved)
        pc = confirm(kind="provider", lines=["Provider: Echo (org.example.Echo)",
                                             "Tool echo (read): Says it back", "  text (string): what to say"])
        if pc is None or not wait_for(lambda: f"wb-ask open {pc} confirm provider" in text()):
            failures.append(f"a provider's confirmation wasn't shown: {pc}")
        settle(0.45)
        key("Escape")
        if confirmed_of(pc)[0] != "no":
            failures.append(f"a provider's confirmation, Escape: {confirmed_of(pc)}")
        wait_for(lambda: f"wb-ask done {pc}" in text(), 5)
        # (a provider's card, as fields: its tools as rows, a row unfolded by
        # Down and Space, the program by a click; the list scrolled to the
        # selection; none of it an answer)
        tools = [{"name": f"t{i}", "sensitivity": "act" if i == 1 else "read", "reach": "local",
                  "description": f"Tool {i}", "arguments": []} for i in range(14)]
        pq = confirm(kind="provider", lines=EVERYTHING, id="org.example.Echo",
                     name="Echo", exec="/usr/bin/python3 /opt/echo/echo_provider.py", description="Echoes",
                     note="Approve to run it.", arguments_known=True, tools=tools, tools_changed=True,
                     description_plain="Echoes text back")
        if pq is None or not wait_for(lambda: f"wb-ask open {pq} confirm provider" in text()):
            failures.append(f"a provider's card, as fields, wasn't shown: {pq}")
        elif not wait_for(lambda: re.search(rf"wb-ask provider {pq} changed plain program", text())):
            failures.append("the card doesn't show that its tools changed, or what assistants read")
        else:
            settle(0.6)
            key("Down")
            key("space")
            if not wait_for(lambda: f"wb-ask tool {pq} 1 open" in text()):
                failures.append("Down and Space didn't unfold the second tool")
            for _ in range(13):
                key("Down")
            if not wait_for(lambda: re.search(rf"wb-ask provider {pq}(?: [a-z]+)* program \d+ \d+ tools from [1-9]", text())):
                failures.append("the list didn't scroll to the selected tool")
            for _ in range(16):  # (more than enough: held at the first)
                key("Up")
            if not wait_for(lambda: re.findall(rf"wb-ask provider {pq}(?: [a-z]+)* program \d+ \d+ tools from (\d+)",
                                               text())[-1:] == ["0"]):
                failures.append(f"the list didn't scroll back up with the selection: {pq} "
                                f"{re.findall(rf'wb-ask provider {pq}(?: [a-z]+)* program [0-9]+ [0-9]+ tools from ([0-9]+)', text())[-4:]}")
            m = re.findall(rf"wb-ask rect {pq} (-?\d+) (-?\d+) \d+ \d+", text())
            prog = re.findall(rf"wb-ask provider {pq}(?: [a-z]+)* program (\d+) (\d+)", text())
            if m and prog and wins:
                g = wins[-1].get_geometry()
                xtest.fake_input(d, X.MotionNotify, x=g.x + int(m[-1][0]) + int(prog[-1][0]),
                                 y=g.y + int(m[-1][1]) + int(prog[-1][1]))
                d.sync()
                time.sleep(0.05)
                xtest.fake_input(d, X.ButtonPress, 1)
                xtest.fake_input(d, X.ButtonRelease, 1)
                d.sync()
                if not wait_for(lambda: f"wb-ask program {pq} open" in text()):
                    failures.append("a click on the program row didn't unfold it")
                time.sleep(0.3)  # (the card re-laid out, and its log written, before it's read)
                # (the list's first row shown, clicked: unfolded, not an answer)
                row = re.findall(rf"wb-ask provider {pq}(?: [a-z]+)* program \d+ \d+ tools from \d+ shown \d+ row (\d+) (\d+) (\d+)",
                                 text())
                m = re.findall(rf"wb-ask rect {pq} (-?\d+) (-?\d+) \d+ \d+", text())  # (moved: re-centered)
                if row:
                    first, rx, ry = map(int, row[-1])
                    xtest.fake_input(d, X.MotionNotify, x=g.x + int(m[-1][0]) + rx, y=g.y + int(m[-1][1]) + ry)
                    d.sync()
                    time.sleep(0.05)
                    xtest.fake_input(d, X.ButtonPress, 1)
                    xtest.fake_input(d, X.ButtonRelease, 1)
                    d.sync()
                    if not wait_for(lambda: f"wb-ask tool {pq} {first} open" in text()):
                        failures.append(f"a click on a tool's row didn't unfold it ({first})")
                # (the wheel over the card scrolls its list, by pixels)
                xtest.fake_input(d, X.MotionNotify, x=g.x + int(m[-1][0]) + 60, y=g.y + int(m[-1][1]) + 60)
                d.sync()
                time.sleep(0.05)
                scrolls = text().count(f"wb-ask scroll {pq} ")
                for button in (5, 5, 5, 5, 5, 5):
                    xtest.fake_input(d, X.ButtonPress, button)
                    xtest.fake_input(d, X.ButtonRelease, button)
                d.sync()
                if not wait_for(lambda: text().count(f"wb-ask scroll {pq} ") > scrolls):
                    failures.append("the wheel over the card didn't scroll its list")
            # ("Show all": every line it was given, scrolled to the last and no
            # further; then the rows again)
            def click_all():
                at = re.findall(rf"wb-ask (?:rows|everything) {pq} at (\d+) (\d+)", text())
                m = re.findall(rf"wb-ask rect {pq} (-?\d+) (-?\d+) \d+ \d+", text())
                xtest.fake_input(d, X.MotionNotify, x=g.x + int(m[-1][0]) + int(at[-1][0]),
                                 y=g.y + int(m[-1][1]) + int(at[-1][1]))
                d.sync()
                time.sleep(0.05)
                xtest.fake_input(d, X.ButtonPress, 1)
                xtest.fake_input(d, X.ButtonRelease, 1)
                d.sync()
            if wins:
                click_all()
                if not wait_for(lambda: f"wb-ask everything {pq} " in text()):
                    failures.append("Show all didn't show everything on a provider's card")
                before = len(text())
                key("Next")
                if not wait_for(lambda: f"wb-ask scroll {pq} 12\n" in text()[before:]):
                    failures.append("Page Down didn't scroll what Show all shows")
                before = len(text())
                for _ in range(60):
                    xtest.fake_input(d, X.ButtonPress, 5)
                    xtest.fake_input(d, X.ButtonRelease, 5)
                d.sync()

                def ends():
                    return re.findall(rf"wb-ask scroll {pq} (\d+)", text()[before:])
                if not wait_for(lambda: len(ends()) > 3 and ends()[-1] == ends()[-2]) or \
                        not 60 < int(ends()[-1]) < len(EVERYTHING):
                    failures.append(f"everything, scrolled to its end: {ends()[-3:]}")
                before = len(text())
                click_all()
                if not wait_for(lambda: f"wb-ask rows {pq} " in text()[before:]):
                    failures.append("Show less didn't bring the rows back")
            if answer_of(pq, 0.2)[0] is not None or confirmed_of(pq, 0.2)[0] is not None:
                failures.append("unfolding or scrolling answered the card")
            key("Escape")
            if confirmed_of(pq)[0] != "no":
                failures.append(f"the provider's card, Escape: {confirmed_of(pq)}")
            wait_for(lambda: f"wb-ask done {pq}" in text(), 5)
        # (more than the rows hold: counted, the rest said to be under Show all)
        many = [dict(tools[0], name=f"m{i}") for i in range(203)]
        many[0]["arguments"] = [{"name": f"a{i}", "type": "string"} for i in range(204)]
        mq = confirm(kind="provider", lines=EVERYTHING, id="org.example.Echo", name="Echo", exec="/bin/echo",
                     arguments_known=True, tools=many)
        if mq is None or not wait_for(lambda: re.search(rf"wb-ask rows {mq} at \d+ \d+ more 3 4\n", text())):
            failures.append(f"203 tools, one with 204 arguments: {re.findall(rf'wb-ask rows {mq} .*', text())[-1:]}")
        if not shown(mq):  # (its rows are logged as it's laid out, well before it's open)
            failures.append("the card of 203 tools wasn't shown")
        settle(0.45)
        key("Escape")
        if not wait_for(lambda: f"wb-ask done {mq}" in text(), 5):
            failures.append("the card of 203 tools wasn't closed by Escape")
        # (keep denying: Tab past the answers to "15 minutes", Return: denied,
        # and the hub told to keep denying for 15 minutes)
        kq = ask()
        if not shown(kq):
            failures.append("the question to keep denying wasn't shown")
        else:
            settle(0.5)
            for _ in range(4):  # (Deny → Allow Once, This Session, 15 Minutes → keep denying 15 minutes)
                key("Tab")
            key("Return")
            got, details = answer_of(kq)
            if got != "deny" or not details.get("stop_asking") or \
                    not 800 < details.get("stop_until", 0) - time.time() < 1000:
                failures.append(f"keep denying 15 minutes: {got} {details}")
            wait_for(lambda: f"wb-ask done {kq}" in text(), 5)
        # (a program's card: Tab to "1 hour", Return: no, and the hub told to
        # mute the program for an hour)
        mq = confirm(kind="binding", lines=["Profile: safe", "Label: pushy"], by_program=True)
        if mq is None or not shown(mq):
            failures.append("the program's card wasn't shown")
        else:
            settle(0.5)
            for _ in range(3):  # (Not now → yes → 5 minutes → 1 hour)
                key("Tab")
            key("Return")
            got, details = confirmed_of(mq)
            if got != "no" or not 3500 < (details or {}).get("mute_until", 0) - time.time() < 3700:
                failures.append(f"don't ask again for 1 hour: {got} {details}")
            wait_for(lambda: f"wb-ask done {mq}" in text(), 5)
        # (one card at a time: "Exit Waybox?" opened while a question is up
        # holds it back; a question asked meanwhile waits; both shown once
        # the prompt is answered; Escape only, never Return, on the prompt)
        eq = confirm()
        if eq is None or not shown(eq):
            failures.append("the question before the exit prompt wasn't shown")
        else:
            settle(0.5)
            key("F8")
            if not wait_for(lambda: "wb-confirm open" in text() and f"wb-ask hold {eq}" in text()):
                failures.append("the exit prompt didn't hold the question up back")
            later = confirm(kind="binding", lines=["Profile: safe", "Label: later"])
            settle(0.6)
            if later is not None and f"wb-ask open {later} " in text():
                failures.append("a question asked during the exit prompt was shown over it")
            key("Escape")
            if not wait_for(lambda: "wb-confirm no" in text() and text().count(f"wb-ask open {eq} ") >= 2):
                failures.append("the held question wasn't shown again after the prompt")
            if confirmed_of(eq, 0.2)[0] is not None:
                failures.append("the Escape meant for the exit prompt answered the question")
            settle(0.6)
            key("Escape")
            if confirmed_of(eq)[0] != "no":
                failures.append(f"the held question, then Escape: {confirmed_of(eq)}")
            if later is not None:
                if not wait_for(lambda: f"wb-ask open {later} " in text()):
                    failures.append("the question asked during the prompt wasn't shown after it")
                settle(0.6)
                key("Escape")
                confirmed_of(later)
            wait_for(lambda: f"wb-ask done {eq}" in text(), 5)
        # (the rest of the desktop meanwhile: a shortcut runs, and the
        # keyboard is the desktop's again; a click on the card gives it back;
        # a click elsewhere is the windows', the keyboard the desktop's)
        if wins:
            g = wins[-1].get_geometry()

            def click(x, y):
                xtest.fake_input(d, X.MotionNotify, x=g.x + x, y=g.y + y)
                d.sync()
                time.sleep(0.05)
                xtest.fake_input(d, X.ButtonPress, 1)
                xtest.fake_input(d, X.ButtonRelease, 1)
                d.sync()
                time.sleep(0.15)
            nq = ask()
            shown(nq)
            settle(0.6)
            key("F9")
            if not wait_for(lambda: os.path.exists(os.path.join(work, "shortcut-ran"))):
                failures.append("a shortcut didn't run while a card was up")
            if not wait_for(lambda: f"wb-ask keys {nq} desktop" in text()):
                failures.append("a shortcut didn't give the keyboard back to the desktop")
            key("Return")
            time.sleep(0.3)
            if answer_of(nq, 0.1)[0] is not None:
                failures.append("a card without the keyboard answered a key")
            m = re.findall(rf"wb-ask rect {nq} (-?\d+) (-?\d+) (\d+) (\d+)", text())
            if not m:
                failures.append("the card's place wasn't logged")
            else:
                rx, ry, rw, rh = map(int, m[-1])
                # (a virtual pointer's press on the card: nothing, not even the keyboard)
                xtest.fake_input(d, X.MotionNotify, x=g.x + rx + 10, y=g.y + ry + 10)
                d.sync()
                time.sleep(0.1)
                vp = subprocess.Popen([vpointer_client], env=wenv, stdin=subprocess.PIPE,
                                      stdout=subprocess.PIPE, text=True)
                procs.append(vp)
                vp.stdin.write("press\nrelease\n")
                vp.stdin.flush()
                vp.stdout.readline()
                vp.stdout.readline()
                time.sleep(0.2)
                if f"wb-ask keys {nq} card" in text():
                    failures.append("a virtual pointer's press on the card gave it the keyboard")
                vp.stdin.close()
                click(rx + 10, ry + 10)
                if not wait_for(lambda: f"wb-ask keys {nq} card" in text()):
                    failures.append("a click on the card didn't give it the keyboard")
                if answer_of(nq, 0.1)[0] is not None:
                    failures.append("a click on the card, not on a button, answered it")
                click(max(rx - 40, 5), max(ry - 40, 5))
                if not wait_for(lambda: os.path.exists(os.path.join(work, "desktop-clicked"))):
                    failures.append("a click beside the card didn't reach the desktop")
                if text().count(f"wb-ask keys {nq} desktop") < 2:
                    failures.append("a click beside the card didn't give the keyboard back")
                # (a tap on the card, from a physical touchscreen: the card's, as a
                # click is; a touch comes as a press with no pointer behind it)
                outs = ipc(run, sock, {"request": "get_outputs"}).get("outputs", [])
                ow = outs[0].get("width", 1) if outs else 1
                oh = outs[0].get("height", 1) if outs else 1
                taken = text().count(f"wb-ask keys {nq} card")
                for event in ("down", "frame", "up", "frame"):
                    ipc(run, sock, {"request": "test_touch", "event": event, "id": 0,
                                    "x": (rx + 10) / ow, "y": (ry + 10) / oh})
                if not wait_for(lambda: text().count(f"wb-ask keys {nq} card") > taken):
                    failures.append("a tap on the card didn't give it the keyboard")
                click(rx + 10, ry + 10)
                key("Escape")
                if answer_of(nq)[0] != "deny":
                    failures.append(f"the card's keys again, Escape: {answer_of(nq)}")
            wait_for(lambda: f"wb-ask done {nq}" in text(), 5)
        # 7b
        wait_for(lambda: f"wb-ask done {c}" in text(), 5)
        q = ask()
        shown(q)
        combo("Super_L", "Escape")
        if not wait_for(lambda: "changed AssistantsStopped=True" in events() and "stopped" in events()):
            failures.append("the stop key: not stopped")
        if not wait_for(lambda: f"wb-ask closed {q} (stopped)" in text()) or answer_of(q, 0.3)[0] is not None:
            failures.append("the stop key: the question up")
        combo("Super_L", "Escape")
        if not wait_for(lambda: "wb-ask open 0 confirm resume" in text()):
            failures.append("the stop key again: no resume card")
        if "wb-ask asked-by-program" in text():
            failures.append("the user's own resume card said a program asked")
        settle(0.6)
        key("Return")
        time.sleep(0.3)
        if "resumed" in events() or "changed AssistantsStopped=False" in events():
            failures.append("resumed by the default answer")
        wait_for(lambda: text().count("wb-ask done 0") >= 1, 5)
        # (a surface's Propose, through the hub: the same card)
        confirm(kind="resume")
        if not wait_for(lambda: text().count("wb-ask open 0 confirm resume") >= 2):
            failures.append("Confirm kind resume didn't show the resume card")
        if "wb-ask asked-by-program 0" not in text():
            failures.append("a resume card a program asked for didn't say so")
        settle(0.6)
        key("Escape")
        wait_for(lambda: text().count("wb-ask done 0") >= 2, 5)
        if "wb-indicator stopped" not in text():
            failures.append("the indicator didn't show the stop")
        # (the indicator, clicked: bottom right of the monitor; a click
        # elsewhere is the windows', not a request to resume)
        if wins:
            g = wins[-1].get_geometry()
            xtest.fake_input(d, X.MotionNotify, x=g.x + g.width // 3, y=g.y + g.height // 2)
            d.sync()
            xtest.fake_input(d, X.ButtonPress, 1)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            settle(0.4)
            if text().count("wb-ask open 0 confirm resume") != 2:
                failures.append("a click away from the indicator asked to resume")
            xtest.fake_input(d, X.MotionNotify, x=g.x + g.width - 24, y=g.y + g.height - 16)
            d.sync()
            time.sleep(0.1)
            xtest.fake_input(d, X.ButtonPress, 1)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            xtest.fake_input(d, X.MotionNotify, x=g.x + g.width // 2, y=g.y + g.height // 2)
            d.sync()
        if not wait_for(lambda: text().count("wb-ask open 0 confirm resume") >= 3):
            failures.append("clicking the indicator didn't ask to resume")
        settle(0.6)
        key("Right")
        key("Return")
        if not wait_for(lambda: "changed AssistantsStopped=False" in events() and "resumed" in events()):
            failures.append("resume: not resumed")
        if not wait_for(lambda: text().rfind("wb-indicator hidden") > text().rfind("wb-indicator stopped")):
            failures.append("the indicator stayed after resuming")
        wait_for(lambda: text().count("wb-ask done 0") >= 3, 5)
        confirm(kind="resume")
        settle(0.5)
        if text().count("wb-ask open 0 confirm resume") != 3:
            failures.append("the resume card shown while not stopped")
        wait_for(lambda: text().count("wb-ask done 0") >= 3, 5)
        # 8 (the outcome, then gone; checked on the log, in order)
        for qid, want in ((c_no, "Kept as is"), (c, "Allowed")):
            if f"wb-ask acknowledged {qid} {want}" not in text():
                failures.append(f"{qid}: the outcome {want!r} wasn't shown")
            if not wait_for(lambda qid=qid: f"wb-ask done {qid}" in text(), 5):
                failures.append(f"{qid}: the outcome didn't close")
        q = ask()
        shown(q)
        settle(0.45)
        key("Right")
        key("Return")
        answer_of(q)
        q2 = ask()
        time.sleep(0.3)
        if f"wb-ask open {q2} " in text() and f"wb-ask done {q}" not in text():
            failures.append("the next question over the outcome")
        if f"wb-ask acknowledged {q} Allowed once" not in text() or not shown(q2):
            failures.append("allowed once, then the next question")
        settle(0.45)
        key("Escape")
        answer_of(q2)
        # 8b "Ask AI about this window" (before 9, whose lock stays): the hub offers one ask; the window
        # menu shows it (above Close and End Program); a physical choice of
        # it sends AskAbout with the window's id; through a virtual
        # keyboard, nothing.
        with open(cmd, "a") as f:
            f.write(json.dumps({"offers": [["laptop", "Laptop"]]}) + "\n")
        wait_for(lambda: "offered" in events())
        win = subprocess.Popen([dialog_client, "export", "askme"], env=wenv, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(win)
        win_lines = queue.Queue()
        threading.Thread(target=lambda: [win_lines.put(l.strip()) for l in win.stdout], daemon=True).start()
        if not wait_for(lambda: "wb-geom mapped" in text() and "askme" in text(), 5):
            failures.append("the window didn't show")
        settle(0.5)
        # (RedeemActivation: a token the window makes from a physical
        # click's serial: yes, once, for its process only; another token
        # from the same act, no; a typing key's, no)
        geo = re.findall(r"wb-geom \S+ (\d+)x(\d+)\+(-?\d+)\+(-?\d+) askme", text())
        if geo and wins:
            gw, gh, gx, gy = map(int, geo[-1])
            g = wins[-1].get_geometry()
            xtest.fake_input(d, X.MotionNotify, x=g.x + gx + gw // 2, y=g.y + gy + gh // 2)
            d.sync()
            time.sleep(0.05)
            xtest.fake_input(d, X.ButtonPress, 1)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            time.sleep(0.1)

        def token(what="token"):
            """(the window's activation token, made from its last press's serial;
            "token-enter": from the pointer's entering it)"""
            win.stdin.write(what + "\n")
            win.stdin.flush()
            end = time.time() + 5
            while time.time() < end:
                try:
                    line = win_lines.get(timeout=max(end - time.time(), 0.01))
                except queue.Empty:
                    break
                if line.startswith("token "):
                    return line.split()[1]
            return "none"

        def redeem(t, pid):
            n = len([e for e in events() if e.startswith(f"redeem {t} {pid} ")])
            with open(cmd, "a") as f:
                f.write(json.dumps({"redeem": [t, pid]}) + "\n")
            wait_for(lambda: len([e for e in events() if e.startswith(f"redeem {t} {pid} ")]) > n)
            got = [e for e in events() if e.startswith(f"redeem {t} {pid} ")]
            return got[-1].split()[-1] if got else None
        # (the pointer entering it, a serial it was given too: no act)
        if redeem(token("token-enter"), win.pid) != "no":
            failures.append("RedeemActivation: a token from the pointer's entering counted as an act")
        t = token()
        if redeem(t, os.getpid()) != "no":
            failures.append("RedeemActivation: another process redeemed the window's token")
        if redeem(t, win.pid) != "yes":
            failures.append("RedeemActivation: a token from a physical click wasn't the user's act")
        if redeem(t, win.pid) != "no":
            failures.append("RedeemActivation: one token said yes twice")
        if redeem(token(), win.pid) != "no":
            failures.append("RedeemActivation: a second token from one click said yes")
        key("F12")
        if redeem(token(), win.pid) != "no":
            failures.append("RedeemActivation: a typing key counted as an act")
        # (Space: a button pressed by keyboard, the user's act, once)
        key("space")
        t = token()
        if redeem(t, win.pid) != "yes":
            failures.append("RedeemActivation: Space on the focused window didn't count")
        if redeem(t, win.pid) != "no":
            failures.append("RedeemActivation: one Space said yes twice")
        # (a tap on the window from a physical touchscreen: the user's act, once)
        if geo:
            outs = ipc(run, sock, {"request": "get_outputs"}).get("outputs", [])
            ow = outs[0].get("width", 1) if outs else 1
            oh = outs[0].get("height", 1) if outs else 1
            for event in ("down", "frame", "up", "frame"):
                ipc(run, sock, {"request": "test_touch", "event": event, "id": 0,
                                "x": (gx + gw / 2) / ow, "y": (gy + gh / 2) / oh})
            time.sleep(0.2)
            if redeem(token(), win.pid) != "yes":
                failures.append("RedeemActivation: a tap on the window didn't count")
        # (a virtual keyboard's Space never counts)
        if shutil.which("wtype"):
            subprocess.run(["wtype", "-k", "space"], env=wenv, capture_output=True, timeout=10)
            time.sleep(0.2)
            if redeem(token(), win.pid) != "no":
                failures.append("RedeemActivation: a virtual keyboard's Space counted")
        if shutil.which("wtype"):
            subprocess.run(["wtype", "-M", "alt", "-k", "space", "-m", "alt", "-k", "Up", "-k", "Up",
                            "-k", "Up", "-k", "Return"], env=wenv, capture_output=True, timeout=10)
            settle(0.8)
            if any(e.startswith("askabout ") for e in events()) or \
                    "wb-ask-about refused" not in text():
                failures.append("a virtual keyboard chose the ask")
            key("Escape")
        combo("Alt_L", "space")
        for _ in range(3):
            key("Up")
        key("Return")
        if not wait_for(lambda: any(e.startswith("askabout ") for e in events()), 5):
            failures.append(f"choosing the ask sent no AskAbout: {text()[-800:]}")
        else:
            got = [e for e in events() if e.startswith("askabout ")][0].split()
            if len(got) != 4 or got[2] != "laptop" or not got[1] or got[3] != "askme":
                failures.append(f"AskAbout: {got}")
        # 9 (one showing its answer, then two waiting, then the lock)
        wait_for(lambda: f"wb-ask done {q2}" in text(), 5)
        q0 = ask()
        shown(q0)
        settle(0.45)
        key("Escape")
        answer_of(q0)
        q = ask()
        c = confirm()
        locker = subprocess.Popen([lock_client], env=wenv, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        procs.append(locker)
        a, det = answer_of(q)
        if a != "deny" or (det or {}).get("closed") != "locked":
            failures.append(f"the screen locked: {a} {det}")
        a, det = confirmed_of(c)
        if a != "no" or (det or {}).get("closed") != "locked":
            failures.append(f"the screen locked, a confirmation: {a} {det}")
        if len([e for e in events() if e.startswith(f"answered {q0} ")]) != 1:
            failures.append("a question showing its answer was answered again at the lock")
        locker.stdin.write("unlock\n")
        locker.stdin.flush()
        proc.send_signal(signal.SIGTERM)
        proc.wait(timeout=15)
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        if proc.poll() is None:
            proc.kill()
        log.close()
        wbtest.stop_xvfb(xvfb)
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print("events:", events(), file=sys.stderr)
        print(text()[-2500:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
