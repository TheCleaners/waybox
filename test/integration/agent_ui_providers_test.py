#!/usr/bin/env python3
"""Integration test: Agent UI's UI providers (doc/agent-tools.md, "UI
providers"), with the hub's stand-in compositor (agent_harness.py) and two
stand-in providers (ui_provider_standin.py), org.example.UiA and
org.example.UiB ([UI] Kinds=; A before B, by Id), and org.example.Ui0,
first by Id but never approved: its registration refused (no token yet),
never asked.

1. A UI provider's manifest is listed as one (its sensitivity ui) and, once
   registered with the token its approval made, connected; its approval
   card names its kinds.
2. ask goes to A: the agent's claim and a handle_token in its options; the
   answer, given after a wait past CallTimeout, reaches the agent.
3. choose: the item ids it's given map back to the items; form: the values.
4. The user cancels: said so. The agent cancels: A's request is closed.
5. A fails (a D-Bus error): B gets it, no Close.
6. A doesn't answer within UiTimeout: closed on A (confirmed), then B; an
   answer A gives as it closes is discarded.
7. A secret ask, A not answering nor closing: fails, B never asked.
8. Outputs: opened, appended to, closed, on A; another agent's append to
   it refused; one whose agent goes away is closed. Progress reaches A.
9. A goes away while one waits: B gets it.
10. Each provider's process is told to the compositor (UiRequest) before
    anything goes to it, and when nothing of it is open; refused, nothing
    is sent to it.
11. Waybox's own window (a stand-in, as WAYBOX_AGENT_UI): never asked
    while an installed provider takes the request; when none does, the
    hub starts it (once) and it answers. Its Id can't be registered.
12. The user's choice ([Agent UI] in settings.ini): Waybox's window chosen
    for ask goes before B; a kind turned off is refused, the agent told
    why, its provider never asked; another kind goes on as before. A UI
    provider's record lists its kinds.

Usage: agent_ui_providers_test.py <hub> <compositor interface XML> <AgentUI1 XML>
"""
import json
import os
import queue
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)
import wbtest

NAME, PATH, IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"
HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "ui_provider_standin.py")


class Standin:
    def __init__(self, exe, sock, pid, ui_xml, token="-"):
        code = f"import sys; sys.argv[0] = {SCRIPT!r}; exec(open({SCRIPT!r}).read())"
        self.p = subprocess.Popen([exe, "-c", code, sock, pid, token, ui_xml], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True)
        self.lines = queue.Queue()
        threading.Thread(target=lambda: [self.lines.put(l.rstrip("\n")) for l in self.p.stdout],
                         daemon=True).start()

    def line(self, prefix, timeout=8):
        end = time.time() + timeout
        while time.time() < end:
            try:
                ln = self.lines.get(timeout=max(end - time.time(), 0.01))
            except queue.Empty:
                break
            if ln.startswith(prefix):
                return ln
        return None

    def none(self, prefix, wait=0.8):
        return self.line(prefix, wait) is None

    def send(self, text):
        self.p.stdin.write(text + "\n")
        self.p.stdin.flush()

    def stop(self):
        if self.p.poll() is None:
            self.p.stdin.close()
            try:
                self.p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.p.kill()


def main():
    hub, xml, ui_xml = sys.argv[1:4]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-uiprov-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n[Tunables]\nCallTimeout=600 ms\nUiTimeout=500 ms\n")
    tools = os.path.join(work, "data", "agents", "tools")
    os.makedirs(tools)
    bindir = os.path.join(work, "bin")
    os.makedirs(bindir)
    uiprov = os.path.join(bindir, "uiprov")  # (a copy of python: its own program)
    shutil.copy2(os.path.realpath(sys.executable), uiprov)
    for pid in ("org.example.Ui0", "org.example.UiA", "org.example.UiB"):
        with open(os.path.join(tools, pid + ".ini"), "w") as f:
            f.write(f"[Provider]\nVersion=1\nId={pid}\nName={pid}\nMode=registers\nExec={uiprov}\n\n"
                    "[UI]\nKinds=ask, choose,form,output,progress\n")
    builtin_log = os.path.join(work, "builtin.log")
    builtin = os.path.join(bindir, "waybox-agent-ui")  # (Waybox's window, played by the stand-in)
    code = f"import sys; sys.argv[0] = {SCRIPT!r}; exec(open({SCRIPT!r}).read())"
    with open(builtin, "w") as f:
        f.write(f"#!/bin/sh\nexec {shlex.quote(uiprov)} -c {shlex.quote(code)} --stdin "
                f"{shlex.quote(ui_xml)} >> {shlex.quote(builtin_log)} 2>&1\n")
    os.chmod(builtin, 0o755)
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "WAYBOX_AGENT_UI": builtin},
                agent_ui=True)
    sock = os.path.join(h.run_dir, "agents", "tools", "hub")
    failures = []
    standins = []
    conn = Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    def wait(pred, timeout=8):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.05)
        return pred()

    def providers():
        try:
            r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                               GLib.Variant("(ss)", (IFACE, "Providers")), None, Gio.DBusCallFlags.NONE,
                               3000, None)
            return {p.get("id"): p for p in r.unpack()[0]}
        except GLib.Error:
            return {}

    def approve(pid):
        h.confirm_answers = [True]
        n = len(h.confirms)
        conn.call_sync(NAME, PATH, IFACE, "Propose",
                       GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                 "id": GLib.Variant("s", pid)},)),
                       None, Gio.DBusCallFlags.NONE, 3000, None)
        wait(lambda: len(h.confirms) > n)
        # (done once it's approved: its token made)
        wait(lambda: providers().get(pid, {}).get("state") == "approved")
        return h.confirms[n] if len(h.confirms) > n else {}

    tokens = os.path.join(work, "config", "agents", "tools", "tokens", "providers")

    def start(pid):
        token = os.path.join(tokens, pid + ".token")
        before = h.hub_log().count(f"agent UI: {pid} renders")  # (started before, maybe)
        s = Standin(uiprov, sock, pid, ui_xml, token if os.path.exists(token) else "-")
        standins.append(s)
        got = s.line("answer ")
        if got is None or json.loads(got.split(' ', 1)[1]).get('ok') is not True or \
                json.loads(got.split(' ', 1)[1]).get('state') != "approved":
            failures.append(f"{pid} registering: {got}")
        if s.line("ready") is None or \
                not wait(lambda: h.hub_log().count(f"agent UI: {pid} renders") > before):
            failures.append(f"{pid}: no D-Bus with the hub: {h.hub_log()[-600:]}")
        return s

    rid = iter(range(1, 100000))

    def call(agent, name, args, wait_answer=True):
        r = next(rid)
        agent.call(r, name, args)
        return (agent.answer(r, timeout=15) or {}) if wait_answer else r

    def sc(r):
        return r.get("result", {}).get("structuredContent", {})

    def token(line):
        return line.split(" ", 3)[2] if line else "none"

    try:
        # 1
        wait(lambda: "org.example.UiA" in providers())  # (the hub on the bus)
        p = providers().get("org.example.UiA", {})
        if p.get("highest") != "ui" or p.get("state") != "pending":
            failures.append(f"a UI provider as listed: {p}")
        card = approve("org.example.UiA")
        if not any("Agent UI" in l and "ask, choose, form, output, progress" in l
                   for l in card.get("lines", [])):
            failures.append(f"a UI provider's card doesn't name its kinds: {card.get('lines')}")
        approve("org.example.UiB")
        # (first by Id, never approved: no token, its registration refused)
        z_ = Standin(uiprov, sock, "org.example.Ui0", ui_xml)
        standins.append(z_)
        got = z_.line("answer ")
        if got is None or "not approved yet" not in got:
            failures.append(f"an unapproved UI provider registering: {got}")
        a_ = start("org.example.UiA")
        b_ = start("org.example.UiB")
        if not providers().get("org.example.UiA", {}).get("connected"):
            failures.append(f"a registered UI provider isn't connected: {providers().get('org.example.UiA')}")
        ag = h.agent()
        # 2
        r = call(ag, "ui__ask", {"prompt": "Your name?", "default": "Ada"}, wait_answer=False)
        got = a_.line("call Ask ")
        args = json.loads(got.split(" ", 3)[3]) if got else []
        if not got or args[0] != "Your name?" or args[1].get("from") != "an assistant" or \
                args[1].get("default") != "Ada" or not args[1].get("handle_token"):
            failures.append(f"ask, as A got it: {got}")
        time.sleep(1.5)  # (past CallTimeout: kept alive)
        a_.send(f"respond {token(got)} 0 " + json.dumps({"text": "Grace"}))
        ans = ag.answer(r, timeout=10) or {}
        if sc(ans).get("text") != "Grace":
            failures.append(f"ask's answer, after a wait past CallTimeout: {json.dumps(ans)[:300]}")
        # 3
        r = call(ag, "ui__choose", {"prompt": "Color?", "items": ["red", "green"], "multiple": True},
                 wait_answer=False)
        got = a_.line("call Choose ")
        if not got or json.loads(got.split(" ", 3)[3])[1] != [["0", "red"], ["1", "green"]]:
            failures.append(f"choose, as A got it: {got}")
        a_.send(f"respond {token(got)} 0 " + json.dumps({"chosen": ["1", "7"]}))
        if sc(ag.answer(r, timeout=10) or {}).get("chosen") != ["green"]:
            failures.append("choose's ids weren't mapped back to its items")
        # (its fields in the agent's order, not sorted: #571)
        r = call(ag, "ui__form", {"title": "Size", "schema": {"type": "object", "properties": {
                     "n": {"type": "integer"}, "email": {"type": "string"},
                     "about": {"type": "object", "properties": {"z": {}, "a": {}}}}}},
                 wait_answer=False)
        got = a_.line("call Form ")
        sent = json.loads(json.loads(got.split(" ", 3)[3])[1]) if got else {}
        props = sent.get("properties", {})
        if list(props) != ["n", "email", "about"] or list(props.get("about", {}).get("properties", {})) != ["z", "a"]:
            failures.append(f"form's fields not in the agent's order: {got}")
        a_.send(f"respond {token(got)} 0 " + json.dumps({"values": '{"n": 3}'}))
        if sc(ag.answer(r, timeout=10) or {}).get("values") != {"n": 3}:
            failures.append(f"form's values: {got}")
        # 4
        r = call(ag, "ui__ask", {"prompt": "Q?"}, wait_answer=False)
        got = a_.line("call Ask ")
        a_.send(f"respond {token(got)} 1 {{}}")
        if sc(ag.answer(r, timeout=10) or {}).get("cancelled") is not True:
            failures.append("the user's cancel wasn't said")
        r = call(ag, "ui__ask", {"prompt": "Q?"}, wait_answer=False)
        got = a_.line("call Ask ")
        time.sleep(0.2)
        ag.cancel(r)
        if a_.line(f"close {token(got)}") is None:
            failures.append("a cancelled ask wasn't closed on its provider")
        # 5
        a_.send("mode error")
        r = call(ag, "ui__ask", {"prompt": "Q5?"}, wait_answer=False)
        a_.line("call Ask ")
        got = b_.line("call Ask ")
        if got is None:
            failures.append("A failed: B didn't get it")
        else:
            b_.send(f"respond {token(got)} 0 " + json.dumps({"text": "from B"}))
            if sc(ag.answer(r, timeout=10) or {}).get("text") != "from B":
                failures.append("B's answer, after A failed")
        # 6
        a_.send("mode hang")
        r = call(ag, "ui__ask", {"prompt": "Q6?"}, wait_answer=False)
        ga = a_.line("call Ask ")
        closed = a_.line(f"close {token(ga)}", 4)
        got = b_.line("call Ask ", 4)
        if closed is None or got is None:
            failures.append(f"A silent: closed {closed}, then B {got}")
        else:
            b_.send(f"respond {token(got)} 0 " + json.dumps({"text": "B again"}))
            if sc(ag.answer(r, timeout=10) or {}).get("text") != "B again":
                failures.append("B's answer, after A timed out")
        # 6b: an answer as it closes: discarded, B asked
        a_.send("mode hang-late")
        r = call(ag, "ui__ask", {"prompt": "Q6b?"}, wait_answer=False)
        a_.line("call Ask ")
        got = b_.line("call Ask ", 4)
        if got is not None:
            b_.send(f"respond {token(got)} 0 " + json.dumps({"text": "B's"}))
        if sc(ag.answer(r, timeout=10) or {}).get("text") != "B's":
            failures.append("an answer after the Close was taken")
        # 7
        a_.send("mode hang-noclose")
        r = call(ag, "ui__ask", {"prompt": "Password?", "secret": True}, wait_answer=False)
        a_.line("call Ask ")
        ans = ag.answer(r, timeout=10) or {}
        if "not asked again elsewhere" not in json.dumps(ans):
            failures.append(f"a secret, A neither answering nor closing: {json.dumps(ans)[:300]}")
        if not b_.none("call Ask "):
            failures.append("a secret was asked a second time, on B")
        a_.send("mode normal")
        # 8
        r = call(ag, "ui__output_open", {"title": "Build log"})
        oid = sc(r).get("id")
        if not oid or a_.line("open out") is None:
            failures.append(f"output_open: {json.dumps(r)[:300]}")
        call(ag, "ui__output_append", {"id": oid, "text": "compiling"})
        if a_.line("append out") is None:
            failures.append("output_append didn't reach A")
        other = h.agent()
        r = call(other, "ui__output_append", {"id": oid, "text": "forged"})
        if "of yours" not in json.dumps(r) or not a_.none("append out"):
            failures.append(f"another agent appended to an output: {json.dumps(r)[:200]}")
        call(ag, "ui__output_close", {"id": oid})
        if a_.line("closeout out") is None:
            failures.append("output_close didn't reach A")
        call(other, "ui__output_open", {"title": "Other's"})
        a_.line("open out")
        other.close()
        try:
            other.f.close()
        except OSError:
            pass
        if a_.line("closeout out") is None:
            failures.append("an output left by an agent that went away wasn't closed")
        r = call(ag, "ui__progress", {"id": "build", "fraction": 0.5, "text": "half"})
        got = a_.line("progress ")
        if got is None or not got.split(" ")[1].endswith("/build") or " 0.5 half" not in got:
            failures.append(f"progress: {got} {json.dumps(r)[:200]}")
        # 9
        r = call(ag, "ui__ask", {"prompt": "Q9?"}, wait_answer=False)
        a_.line("call Ask ")
        a_.stop()
        got = b_.line("call Ask ")
        if got is None:
            failures.append("A went away while one waited: B didn't get it")
        else:
            b_.send(f"respond {token(got)} 0 " + json.dumps({"text": "B at last"}))
            if sc(ag.answer(r, timeout=10) or {}).get("text") != "B at last":
                failures.append("B's answer, after A went away")
        if not z_.none("call ", 0.1):
            failures.append("a pending UI provider was asked")
        # 10: the compositor told of A's process before A got anything, and
        # when it had nothing open; refused, nothing goes to the provider
        ui = [u for u in h.ui_requests if u[0] == "org.example.UiB"]
        if not ui or ui[0][2] is not True or ui[0][1] != b_.p.pid:
            failures.append(f"B's process not told to the compositor first: {ui[:3]}")
        if not wait(lambda: any(u[0] == "org.example.UiA" and u[2] is False for u in h.ui_requests)):
            failures.append(f"A's process never said done: {h.ui_requests[-6:]}")
        h.ui_refuse = True
        r = call(ag, "ui__ask", {"prompt": "Q10?"})
        if not b_.none("call Ask ") or "no UI provider answered" not in json.dumps(r):
            failures.append(f"a provider whose process the compositor refused was sent it: {json.dumps(r)[:200]}")
        h.ui_refuse = False
        # 10b: refused in the settings while it holds an OpenOutput (stopped):
        # the call answered by the next one, at once; the name an agent gives
        # itself is shown escaped and bounded
        c_ = start("org.example.UiA")
        claims = h.agent()
        claims.send({"jsonrpc": "2.0", "id": 0, "method": "initialize",
                     "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                                "clientInfo": {"name": "Bank\n\u202eevil" + "x" * 100, "version": "1"}}})
        claims.answer(0)
        c_.p.send_signal(signal.SIGSTOP)
        t0 = time.time()
        r = call(claims, "ui__output_open", {"title": "Held"}, wait_answer=False)
        time.sleep(0.2)
        conn.call_sync(NAME, PATH, IFACE, "RefuseProvider", GLib.Variant("(s)", ("org.example.UiA",)), None,
                       Gio.DBusCallFlags.NONE, 3000, None)
        ans = claims.answer(r, timeout=10) or {}
        got = b_.line("open out")
        if not sc(ans).get("id") or got is None or time.time() - t0 > 3 or \
                "org.example.UiA: OpenOutput failed" not in h.hub_log():
            failures.append(f"an output held by a provider that was refused: {json.dumps(ans)[:300]}, {got}")
        c_.p.send_signal(signal.SIGCONT)
        # (the same while the compositor hasn't said it took its process)
        approve("org.example.UiA")
        start("org.example.UiA")
        h.ui_silent = True
        asked = len(h.ui_requests)
        r = call(claims, "ui__output_open", {"title": "Held again"}, wait_answer=False)
        if not wait(lambda: any(u[0] == "org.example.UiA" and u[2] for u in h.ui_requests[asked:])) or \
                not h.ui_held:
            failures.append(f"the compositor wasn't told of UiA's process again: {h.ui_requests[asked:]}")
        h.ui_silent = False
        conn.call_sync(NAME, PATH, IFACE, "RefuseProvider", GLib.Variant("(s)", ("org.example.UiA",)), None,
                       Gio.DBusCallFlags.NONE, 3000, None)
        ans = claims.answer(r, timeout=10) or {}
        if not sc(ans).get("id") or b_.line("open out") is None:
            failures.append(f"an output waiting on the compositor, its provider refused: {json.dumps(ans)[:300]}")
        r = call(claims, "ui__ask", {"prompt": "Q10b?"}, wait_answer=False)
        got = b_.line("call Ask ")
        said = json.loads(got.split(" ", 3)[3])[1].get("from", "") if got else ""
        if "Bank\\x0a" not in said or "\u202e" in said or "\n" in said or len(said) > 130:
            failures.append(f"an agent's claimed name on a UI provider: {said!r}")
        if got:
            b_.send(f"respond {token(got)} 1 {{}}")
        claims.answer(r, timeout=10)
        claims.close()
        # 11
        def builtin_text():
            try:
                with open(builtin_log) as f:
                    return f.read()
            except OSError:
                return ""
        if "call " in builtin_text():
            failures.append(f"Waybox's window was asked while others could: {builtin_text()[-300:]}")
        b_.send("mode error")
        r = call(ag, "ui__ask", {"prompt": "Q11?"})
        if sc(r).get("text") != "builtin" or "call Ask" not in builtin_text():
            failures.append(f"B failed, Waybox's window: {json.dumps(r)[:300]} {builtin_text()[-300:]}")
        r = call(ag, "ui__ask", {"prompt": "Q11b?"})
        started = h.hub_log().count("Waybox's window started")
        if sc(r).get("text") != "builtin" or started != 1:
            failures.append(f"Waybox's window again: {json.dumps(r)[:200]}, started {started} times")
        b_.send("mode normal")
        fake = Standin(uiprov, sock, "org.waybox.AgentUI", ui_xml)
        standins.append(fake)
        got = fake.line("answer ")
        if got is None or json.loads(got.split(" ", 1)[1]).get("ok") is not False or "reserved" not in got:
            failures.append(f"a provider registered as Waybox's window: {got}")
        # 12
        if providers().get("org.example.UiB", {}).get("kinds") != ["ask", "choose", "form", "output", "progress"]:
            failures.append(f"a UI provider's kinds as listed: {providers().get('org.example.UiB')}")
        user = os.path.join(work, "config", "agents", "tools")
        os.makedirs(user, exist_ok=True)

        def choose(text):
            with open(os.path.join(user, "settings.ini"), "w") as f:
                f.write(text)
            time.sleep(1.0)  # (the hub reads it once the file settles)

        b_.line("(nothing: what earlier steps left read)", timeout=0.3)
        choose("[Agent UI]\nask=org.waybox.AgentUI\n")
        r = call(ag, "ui__ask", {"prompt": "Q12?"})
        if sc(r).get("text") != "builtin" or b_.line("call Ask ", timeout=0.5) is not None:
            failures.append(f"Waybox's window chosen for ask: {json.dumps(r)[:300]}")
        choose("[Agent UI]\nask=off\nnotify=off\n")
        asked = builtin_text().count("call Ask")
        for tool, args in (("ui__ask", {"prompt": "Q12b?"}), ("ui__notify", {"title": "Hi"})):
            r = call(ag, tool, args)
            if "turned off" not in json.dumps(r.get("error", {})):
                failures.append(f"{tool} turned off: {json.dumps(r)[:300]}")
        if builtin_text().count("call Ask") != asked or b_.line("call Ask ", timeout=0.5) is not None:
            failures.append("a kind turned off was still asked of a provider")
        r = call(ag, "ui__choose", {"prompt": "Q12c?", "items": ["x", "y"]}, wait_answer=False)
        if b_.line("call Choose ") is None:
            failures.append("choose, not turned off, didn't reach B")
        ag.close()
    finally:
        for s in standins:
            s.stop()
        h.stop()
        bus.terminate()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-3000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
