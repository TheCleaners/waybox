#!/usr/bin/env python3
"""Integration test: Waybox's own Agent UI window (waybox-agent-ui), on a
headless Waybox with its hub, an agent through waybox-mcp
(doc/agent-tools.md, "UI providers").

1. ask: the hub starts Waybox's window (no other provider installed); its
   window is agent UI (not focused, framed, input paused); clicked after
   the pause and typed into, the answer reaches the agent.
2. choose: Escape cancels; said so.
3. form: a field that isn't a whole number keeps it open (nothing sent)
   and is focused; fixed, the values come back typed (the integer a
   number).
4. output: opened, appended to, its progress shown, closed: the window
   stays for the user; progress of its own: a window that goes once done.
5. The window was started once for all of it.
6. The agent goes away while a question waits: its window closes.

Typing needs wtype (skipped without it).

Usage: agent_ui_builtin_test.py <waybox> <hub> <shim> <vpointer_client> <agent-ui> <source root>
"""
import json
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import wbtest

SKIP = 77
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}
APP = "org.waybox.AgentUI"


class Agent:
    """One waybox-mcp session: requests sent as they come, answers by id."""

    def __init__(self, shim, env):
        self.p = subprocess.Popen([shim], env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True)
        wbtest.reap_on_exit(self.p)
        self.answers = {}
        self.lock = threading.Lock()
        self.next = 1
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        for line in self.p.stdout:
            try:
                m = json.loads(line)
            except ValueError:
                continue
            if "id" in m:
                with self.lock:
                    self.answers[m["id"]] = m

    def send(self, name, args):
        i = self.next
        self.next += 1
        req = {"jsonrpc": "2.0", "id": i, "method": "tools/call",
               "params": {"name": name, "arguments": args, "_meta": META}}
        self.p.stdin.write(json.dumps(req) + "\n")
        self.p.stdin.flush()
        return i

    def answer(self, i, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                if i in self.answers:
                    return self.answers.pop(i)
            time.sleep(0.05)
        return None

    def call(self, name, args, timeout=10.0):
        return self.answer(self.send(name, args), timeout)


def structured(r):
    return (r or {}).get("result", {}).get("structuredContent", {})


def main():
    waybox, hub, shim, vpointer, agent_ui, root = sys.argv[1:7]
    if not shutil.which("wtype"):
        print("SKIP: no wtype", file=sys.stderr)
        return SKIP
    failures = []
    work = tempfile.mkdtemp(prefix="waybox-uibuiltin-", dir="/tmp")
    run = os.path.join(work, "run")
    os.makedirs(run, 0o700)
    os.makedirs(os.path.join(work, "config", "agents", "tools"))
    with open(os.path.join(work, "config", "agents", "tools", "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nEnabled=true\n")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n")
    env = dict(os.environ, WLR_BACKENDS="headless", WLR_RENDERER="pixman", XDG_RUNTIME_DIR=run,
               XDG_CONFIG_HOME=os.path.join(work, "config"), XDG_CONFIG_DIRS=os.path.join(work, "etc"),
               XDG_DATA_HOME=os.path.join(work, "data"), XDG_DATA_DIRS=os.path.join(root, "data"),
               WB_RC_XML="", WB_MENU_XML="", WAYBOX_AGENT_HUB=hub, WAYBOX_AGENT_UI=agent_ui)
    for k in ("WAYLAND_DISPLAY", "DISPLAY", "WAYBOX_SOCK", "WAYBOX_PID", "AGENT_TOOLS_SOCKET"):
        env.pop(k, None)
    log_path = os.path.join(work, "waybox.log")
    log = open(log_path, "w")
    proc = subprocess.Popen([waybox, "--debug"], env=env, stdout=log, stderr=subprocess.STDOUT)
    wbtest.reap_on_exit(proc)
    procs = []

    def text():
        with open(log_path, errors="replace") as f:
            return f.read()

    def wait_for(pred, timeout=10.0):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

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
        if not wait_for(lambda: "org.waybox.Waybox: 16 tools" in text()):
            failures.append("the hub didn't take the compositor's tools")
        agent = Agent(shim, env)
        procs.append(agent.p)
        looker = Agent(shim, env)  # (another connection, to look at windows)
        procs.append(looker.p)

        def ours():
            r = looker.call("waybox__list_windows", {})
            return [w for w in structured(r).get("windows", []) if w.get("app_id") == APP]

        def titles():
            mine = {w["id"] for w in ours()}
            r = looker.call("waybox__window_titles", {})
            return [w.get("title") for w in structured(r).get("windows", []) if w.get("id") in mine]

        ptr = subprocess.Popen([vpointer], env=cenv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        procs.append(ptr)

        def pointer(cmd):
            ptr.stdin.write(cmd + "\n")
            ptr.stdin.flush()
            ptr.stdout.readline()

        def click_header(w):
            """Its header ("From ..."): focuses the window, presses nothing."""
            pointer("move -10000 -10000")
            pointer(f"move {w['x'] + 40} {w['y'] + 22}")
            pointer("press")
            pointer("release")

        def wtype(*args):
            subprocess.run(["wtype", *args], env=cenv, capture_output=True, timeout=10)
            time.sleep(0.2)

        def window_up():
            """The window, once shown and past its input pause."""
            got = []
            if not wait_for(lambda: bool(got.extend(ours()) or got)):
                return None
            time.sleep(1.2)  # (InputPause)
            return ours()[0] if ours() else None

        # 1
        i = agent.send("ui__ask", {"prompt": "Your name?"})
        w = window_up()
        if w is None:
            failures.append(f"no window for ask: {text()[-1500:]}")
            return 1
        if "Waybox's window started" not in text():
            failures.append("the hub didn't say it started Waybox's window")
        if f"wb-agent-ui window {APP}" not in text():
            failures.append("Waybox's window wasn't taken for agent UI")
        if w.get("focused"):
            failures.append("the window took the keyboard as it appeared")
        click_header(w)
        if not wait_for(lambda: any(x.get("focused") for x in ours()), 3):
            failures.append("a click on the window didn't focus it")
        wtype("Ada")
        wtype("-k", "Return")
        r = agent.answer(i)
        if structured(r).get("text") != "Ada":
            failures.append(f"ask's answer: {r}")
        if not wait_for(lambda: not ours(), 3):
            failures.append("the ask window stayed after its answer")
        # 2
        i = agent.send("ui__choose", {"prompt": "A color?", "items": ["red", "green", "blue"]})
        w = window_up()
        if w is None:
            failures.append("no window for choose")
        else:
            click_header(w)
            wtype("-k", "Escape")
            r = agent.answer(i)
            if not structured(r).get("cancelled") and "cancel" not in json.dumps(r).lower():
                failures.append(f"choose, Escape: {r}")
        # 3
        # (keys in alphabetical order: the hub sorts them for now, #571)
        schema = {"type": "object", "properties": {
            "name": {"type": "string", "title": "Name"},
            "years": {"type": "integer", "title": "Years"}}, "required": ["name"]}
        i = agent.send("ui__form", {"title": "About you", "schema": schema})
        w = window_up()
        if w is None:
            failures.append("no window for form")
        else:
            click_header(w)
            wtype("Grace")
            wtype("-k", "Tab")
            wtype("3x")
            wtype("-k", "Return")
            if agent.answer(i, 1.0) is not None:
                failures.append("a form with a bad number was sent")
            # (the bad field focused, its text selected: typed over)
            wtype("36")
            wtype("-k", "Return")
            r = agent.answer(i)
            if structured(r).get("values") != {"name": "Grace", "years": 36}:
                failures.append(f"form's values: {r}")
        # 4
        r = agent.call("ui__output_open", {"title": "Build log"})
        oid = structured(r).get("id")
        if not oid:
            failures.append(f"output_open: {r}")
        else:
            for line in ("one\n", "two\n"):
                r = agent.call("ui__output_append", {"id": oid, "text": line})
                if not structured(r).get("added"):
                    failures.append(f"output_append: {r}")
            r = agent.call("ui__progress", {"id": oid, "fraction": 0.5, "text": "half"})
            if not structured(r).get("shown"):
                failures.append(f"progress on an output: {r}")
            r = agent.call("ui__output_close", {"id": oid})
            if not structured(r).get("closed"):
                failures.append(f"output_close: {r}")
            time.sleep(0.5)
            if "Build log" not in titles():
                failures.append(f"a closed output's window went: {titles()}")
        r = agent.call("ui__progress", {"id": "sync", "fraction": 0.5, "text": "copying"})
        if not wait_for(lambda: "Progress from an assistant" in titles(), 3):
            failures.append(f"no progress window: {r} {titles()}")
        agent.call("ui__progress", {"id": "sync", "fraction": 1, "text": "copied"})
        if not wait_for(lambda: "Progress from an assistant" not in titles(), 5):
            failures.append("a finished progress window stayed")
        # 5
        if text().count("Waybox's window started") != 1:
            failures.append(f"Waybox's window started {text().count(chr(39) + 's window started')} times")
        # 6
        agent.send("ui__ask", {"prompt": "Still there?"})
        if not wait_for(lambda: "Still there?" in "".join(titles()) or len(ours()) >= 2, 5):
            pass  # (the title is the kind's: only the count tells)
        n = len(ours())
        agent.p.terminate()
        agent.p.wait(5)
        if not wait_for(lambda: len(ours()) < n, 5):
            failures.append("the departed agent's question stayed open")
        if proc.poll() is not None:
            failures.append("waybox exited")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(10)
            except subprocess.TimeoutExpired:
                proc.kill()
        log.close()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(text()[-3000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
