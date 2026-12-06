#!/usr/bin/env python3
"""Integration test: Agent UI's reserved `ui` provider in the hub (a
stand-in compositor, agent_harness.py), with a stand-in notification daemon
(notifications_standin.py) on a private bus. Preset=full first, then safe.

1. The ui tools are offered: notify, ask, choose, form, output_open,
   output_append, output_close, progress, pick_file.
2. notify without buttons: shown at once; marked as the agent's ("From an
   assistant..."), its body plain text (markup escaped), its category hint
   x-agent-ui.
3. notify with buttons: waits for the user past CallTimeout (the hub says
   it's waiting), then the button chosen comes back.
4. The agent cancels a waiting notice: the notice is closed.
5. The agent goes away while one waits: the notice is closed.
6. ask: no UI provider renders it yet, said plainly.
6b. The user mutes the agent's windows (MuteWindows): its notice waiting
   for a button closes, its call ends; its next ui request is refused with
   the time it ends; Agents and WindowMutes say so. It's unbound: only
   that connection is muted (another agent isn't), not kept in mutes.ini.
   Unmuted (UnmuteWindows): shown again. An agent that isn't there:
   InvalidArgs. Muted again, it leaves: that mute goes with it.
6c. A bound agent muted: by its binding, kept in mutes.ini; connecting
   again with its token, it's still muted.
(Agent UI is offered only with a compositor saying agent_ui, as the
harness does here: the other hub tests see none of it.)
7. safe: the first ui request is asked about; once allowed, the next shows
   unasked (for that connection), another provider's tool at ask still
   asks, and a new connection is asked again.

Usage: agent_ui_test.py <hub> <compositor interface XML>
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
TOOLS = ["ui__ask", "ui__choose", "ui__form", "ui__notify", "ui__output_append", "ui__output_close",
         "ui__output_open", "ui__pick_file", "ui__progress"]


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentui-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    env = dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address)
    daemon = subprocess.Popen([sys.executable, os.path.join(HERE, "notifications_standin.py")],
                              env=env, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    lines = queue.Queue()
    threading.Thread(target=lambda: [lines.put(l.rstrip("\n")) for l in daemon.stdout],
                     daemon=True).start()
    failures = []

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

    def settings(preset, where):
        sysdir = os.path.join(where, "etc", "agents", "tools")
        os.makedirs(sysdir, exist_ok=True)
        with open(os.path.join(sysdir, "settings.ini"), "w") as f:
            f.write(f"[Agent Tools]\nPreset={preset}\n"
                    "[Tunables]\nCallTimeout=600 ms\nInputPause=300 ms\nQuestionRate=30\n")

    rid = iter(range(1, 100000))

    def call(agent, name, args, wait=True):
        r = next(rid)
        agent.call(r, name, args)
        return (agent.answer(r, timeout=15) or {}) if wait else r

    def result(r):
        return r.get("result", {})

    h = None
    try:
        if line_starting("ready") is None:
            print("SKIP: the notification stand-in didn't start", file=sys.stderr)
            return 77
        settings("full", work)
        h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address}, agent_ui=True)
        a = h.agent()
        # 1
        r = next(rid)
        a.send({"jsonrpc": "2.0", "id": r, "method": "tools/list",
                "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                     "io.modelcontextprotocol/clientCapabilities": {}}}})
        listed = (a.answer(r) or {}).get("result", {}).get("tools", [])
        ui = sorted(t["name"] for t in listed if t["name"].startswith("ui__"))
        if ui != TOOLS:
            failures.append(f"the ui tools offered: {ui}")
        # 2
        r = call(a, "ui__notify", {"title": "Build done", "body": "<b>3</b> warnings"})
        shown = line_starting("notify ")
        hints = line_starting("hints ")
        if result(r).get("structuredContent", {}).get("shown") is not True:
            failures.append(f"notify without buttons: {json.dumps(r)[:300]}")
        if shown is None or "Build done|&lt;b&gt;3&lt;/b&gt; warnings\\n\\nFrom an assistant" not in shown:
            failures.append(f"the notice as shown: {shown}")
        if hints is None or "category=x-agent-ui" not in hints:
            failures.append(f"the notice's hints: {hints}")
        # 3: waits past CallTimeout (600 ms) for the user's button
        r3 = call(a, "ui__notify", {"title": "Deploy?", "actions": ["Yes", "No"]}, wait=False)
        shown = line_starting("notify ")
        nid = shown.split()[1] if shown else "0"
        if shown is None or not shown.endswith("|a0,Yes,a1,No"):
            failures.append(f"the buttons as shown: {shown}")
        time.sleep(2.0)
        daemon.stdin.write(f"invoke {nid} a1\n")
        daemon.stdin.flush()
        r = a.answer(r3, timeout=10) or {}
        if result(r).get("structuredContent", {}).get("chosen") != "No":
            failures.append(f"the button chosen, after a wait past CallTimeout: {json.dumps(r)[:300]}")
        # 4: cancelled by the agent: the notice closed
        r4 = call(a, "ui__notify", {"title": "Wait", "actions": ["OK"]}, wait=False)
        shown = line_starting("notify ")
        nid = shown.split()[1] if shown else "0"
        time.sleep(0.2)
        a.cancel(r4)
        if line_starting(f"closed {nid}") is None:
            failures.append("a cancelled notice wasn't closed")
        # 5: the agent goes away: the notice closed
        b = h.agent()
        call(b, "ui__notify", {"title": "Still there?", "actions": ["Yes"]}, wait=False)
        shown = line_starting("notify ")
        nid = shown.split()[1] if shown else "0"
        time.sleep(0.2)
        # (closed as an agent's exit closes it: its reader's file too, which
        # holds the socket open; a shutdown alone is a hang-up on Linux, not
        # on FreeBSD)
        b.close()
        try:
            b.f.close()
        except OSError:
            pass
        if line_starting(f"closed {nid}") is None:
            failures.append("a notice left by an agent that went away wasn't closed")
        # 6
        r = call(a, "ui__ask", {"prompt": "Your name?"})
        if "no UI provider renders ask" not in json.dumps(r):
            failures.append(f"ask without a provider: {json.dumps(r)[:300]}")
        # 6b
        from gi.repository import Gio, GLib
        dbus = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
            Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
        hub_name, hub_path, hub_iface = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"

        def prop(name):
            r = dbus.call_sync(hub_name, hub_path, "org.freedesktop.DBus.Properties", "Get",
                               GLib.Variant("(ss)", (hub_iface, name)), None, Gio.DBusCallFlags.NONE, 3000, None)
            return r.unpack()[0]

        def hub_call(method, sig, args):
            try:
                dbus.call_sync(hub_name, hub_path, hub_iface, method, GLib.Variant(sig, args), None,
                               Gio.DBusCallFlags.NONE, 3000, None)
                return None
            except GLib.Error as e:
                return Gio.DBusError.get_remote_error(e) or e.message

        r6 = call(a, "ui__notify", {"title": "Muted?", "actions": ["OK"]}, wait=False)
        shown = line_starting("notify ")
        nid = shown.split()[1] if shown else "0"
        agent_id = prop("Agents")[0]["id"] if prop("Agents") else ""
        err = hub_call("MuteWindows", "(sx)", (agent_id, int(time.time()) + 600))
        if err is not None or line_starting(f"closed {nid}") is None:
            failures.append(f"muted: its notice wasn't closed ({err})")
        ans = a.answer(r6, timeout=10) or {}
        if "error" not in ans:
            failures.append(f"muted: its waiting call didn't end: {json.dumps(ans)[:200]}")
        r = call(a, "ui__notify", {"title": "Still muted"})
        if "muted this assistant's windows until" not in json.dumps(r) or line_starting("notify ", 1) is not None:
            failures.append(f"muted: a request still shown: {json.dumps(r)[:300]}")
        mutes = prop("WindowMutes")
        agents = prop("Agents")
        if len(mutes) != 1 or mutes[0]["key"] != f"connection:{agent_id}" or mutes[0]["label"] != "harness-agent" or \
                not agents or agents[0].get("windows_muted") != mutes[0]["until"] or \
                agents[0].get("mute_key") != mutes[0]["key"]:
            failures.append(f"muted, as listed: {mutes} {agents}")
        kept = os.path.join(work, "state", "agents", "tools", "mutes.ini")
        if os.path.exists(kept) and "[Windows" in open(kept).read():
            failures.append("a connection's mute was kept in mutes.ini")
        b2 = h.agent()
        r = call(b2, "ui__notify", {"title": "Same program"})
        if result(r).get("structuredContent", {}).get("shown") is not True:
            failures.append(f"another agent was muted with it: {json.dumps(r)[:200]}")
        b2.close()
        if hub_call("UnmuteWindows", "(s)", (mutes[0]["key"] if mutes else "",)) is not None:
            failures.append("UnmuteWindows failed")
        r = call(a, "ui__notify", {"title": "Back"})
        if result(r).get("structuredContent", {}).get("shown") is not True or prop("WindowMutes"):
            failures.append(f"unmuted: {json.dumps(r)[:200]}")
        line_starting("notify ", 2)
        if "InvalidArgs" not in str(hub_call("MuteWindows", "(sx)", ("999", int(time.time()) + 600))):
            failures.append("MuteWindows for no agent wasn't refused")
        hub_call("MuteWindows", "(sx)", (agent_id, int(time.time()) + 600))
        a.close()
        end = time.time() + 5
        while prop("WindowMutes") and time.time() < end:
            time.sleep(0.05)
        if prop("WindowMutes"):
            failures.append(f"a connection's mute outlived it: {prop('WindowMutes')}")
        # 6c
        h.confirm_answers = [True]
        hub_call("Propose", "(a{sv})", ({"kind": GLib.Variant("s", "binding"), "profile": GLib.Variant("s", "full"),
                                          "label": GLib.Variant("s", "laptop")},))
        end = time.time() + 8
        while not prop("Bindings") and time.time() < end:
            time.sleep(0.05)
        binding = prop("Bindings")[0] if prop("Bindings") else {}
        token = open(binding["token_file"]).read().strip() if binding.get("token_file") else ""
        bound = h.agent(token)
        call(bound, "ui__notify", {"title": "hello"})  # (connected, handshaken)
        line_starting("notify ", 2)
        bound_id = [x["id"] for x in prop("Agents") if x.get("label") == "laptop" or x.get("profile") == "full"]
        hub_call("MuteWindows", "(sx)", (bound_id[-1] if bound_id else "", int(time.time()) + 600))
        bound.close()
        time.sleep(0.5)
        again = h.agent(token)
        r = call(again, "ui__notify", {"title": "Back again"})
        mutes = prop("WindowMutes")
        kept = open(kept).read() if os.path.exists(kept) else ""
        if "muted this assistant's windows" not in json.dumps(r) or len(mutes) != 1 or \
                mutes[0]["key"] != "binding:" + binding.get("id", "?") or "[Windows 1]" not in kept:
            failures.append(f"a bound agent's mute: {json.dumps(r)[:200]} {mutes} {kept!r}")
        again.close()
        h.stop()
        # 7: safe: asked once per connection
        # (a hub of its own, in a folder of its own)
        safe = os.path.join(work, "safe")
        os.makedirs(safe)
        settings("safe", safe)
        h = Harness(hub, safe, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address}, agent_ui=True)
        # (destroy raised to ask, confirmed: a tool the ui grant mustn't cover)
        h.confirm_answers = [True]
        user = os.path.join(safe, "config", "agents", "tools")
        os.makedirs(user, exist_ok=True)
        with open(os.path.join(user, "settings.ini"), "w") as f:
            f.write("[Levels]\ndestroy=ask\n")
        end = time.time() + 8
        while not h.confirms and time.time() < end:
            time.sleep(0.05)
        time.sleep(0.5)
        h.answers = ["once", "deny"]
        c = h.agent()
        n = len(h.questions)
        r = call(c, "ui__notify", {"title": "First"})
        if len(h.questions) != n + 1 or result(r).get("structuredContent", {}).get("shown") is not True:
            failures.append(f"safe, the first ui request: asked {len(h.questions) - n}, {json.dumps(r)[:200]}")
        n = len(h.questions)
        r = call(c, "ui__notify", {"title": "Second"})
        if len(h.questions) != n or result(r).get("structuredContent", {}).get("shown") is not True:
            failures.append(f"safe, the next ui request: asked {len(h.questions) - n}, {json.dumps(r)[:200]}")
        # (the ui grant is Agent UI's alone: another provider's tool still asks)
        n = len(h.questions)
        call(c, "harness__zap", {"window": "w-1"})
        if len(h.questions) != n + 1:
            failures.append("the connection's ui grant covered another provider's tool")
        c.close()
        h.answers = ["deny"]
        d = h.agent()
        n = len(h.questions)
        call(d, "ui__notify", {"title": "Another connection"})
        if len(h.questions) != n + 1:
            failures.append("safe, a new connection's ui request wasn't asked about")
        d.close()
        if not any(l.get("event") == "grant" and l.get("scope") == "connection" for l in h.audit()):
            failures.append("the connection's ui grant isn't in the audit")
    finally:
        if h is not None:
            h.stop()
        daemon.stdin.close()
        daemon.kill()
        bus.terminate()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-2500:] if h else "", file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
