#!/usr/bin/env python3
"""Integration test: a sandboxed app offering tools through the Agent portal
(doc/agent-tools.md, "The Agent portal", "Manifests from inside a sandbox";
RegisterProvider), as agent_portal_test.py runs apps: in bwrap, with a
/.flatpak-info of the test's, their desktop files as Flatpak exports them.
Preset=trusted.

1. Its manifest, tied to its app id: none; one another app exported
   (X-Flatpak=); one with another's Id; one the hub would have to start
   (Mode=activated: its Exec never run); the compositor's own Id: each
   Start refused, the user not asked.
2. Listed pending, and on the hub's own registration socket refused.
3. Start: the user's no; then their yes, remembered. No socket before; no
   agent's socket; another Id's manifest refused; then its own.
4. Its tools shown at once, by themselves, once a session; nothing offered
   before the yes to them; "no": still pending, not shown again in that
   session; one connection an app.
5. Approved: offered, called; a tool its manifest doesn't name never; no
   token made for it.
6. Its session closed: its socket closes, its tools go. The restore token:
   started unasked, offered at once, nothing shown. An agent's token isn't
   a provider's.
7. Its definitions changed: withdrawn, its socket closed; pending, not
   shown by itself in a session no yes started; reviewed: offered.
8. The rest of its desktop file changed: still approved; its manifest
   changed: pending.
9. Its remembered answer revoked: session and socket gone. Refused
   (RefuseProvider): socket closed; neither registered nor started again.
10. Its bus connection gone: its socket closes.
11. A host program's manifest of its Id: the app can't take its place.
12. The audit has it.

Skips (exit 77) without dbus-daemon, bwrap (or user namespaces), or the
Python GObject bindings.

Usage: agent_portal_provider_test.py <hub> <compositor interface XML>
"""
import json
import os
import shutil
import socket
import sys
import tempfile
import time

import wbtest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from agent_portal_test import (  # noqa: E402 (skips without GObject bindings)
    HUB_IFACE, HUB_NAME, HUB_PATH, Fatal, Gio, GLib, Harness, Sandboxed, sandbox_works)

APP = "org.example.Notes"


def tool(name, **props):
    return {"name": name, "description": "live text, never shown", "inputSchema": {
        "type": "object", "properties": {k: {"type": "string", "description": v} for k, v in props.items()}}}


FIND, EXTRA = tool("find", text="what to look for"), tool("extra")


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-portalprovider-", dir="/tmp")
    if not sandbox_works(work):
        shutil.rmtree(work, ignore_errors=True)
        print("SKIP: no bwrap, or no user namespaces for it", file=sys.stderr)
        return 77
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n\n[Tunables]\nInputPause=300 ms\nProposeRate=60\n")
    applications = os.path.join(work, "data", "applications")
    manifests = os.path.join(work, "data", "agents", "tools")
    os.makedirs(applications)
    os.makedirs(manifests)
    ran = os.path.join(work, "exec-ran")

    def export(app_id, flatpak=None, mid=None, mode="registers", says="Finds notes", comment="Notes"):
        with open(os.path.join(applications, f"{app_id}.desktop"), "w") as f:
            f.write(f"[Desktop Entry]\nType=Application\nName=Notes\nComment={comment}\n"
                    f"Exec=/usr/bin/flatpak run {app_id}\nX-Flatpak={flatpak or app_id}\n"
                    "Implements=org.freedesktop.AgentProvider1;\n\n"
                    f"[org.freedesktop.AgentProvider1]\nVersion=1\nId={mid or app_id}\nMode={mode}\n"
                    f"Exec=/usr/bin/touch {ran}\nDescription=Your notes\n"
                    f"Tool1=find\nTool1-Sensitivity=read\nTool1-Description={says}\n")

    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    failures = []
    apps = []
    conn = Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    def check(ok, what):
        if not ok:
            failures.append(what() if callable(what) else what)

    def wait(pred, timeout=8):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.03)
        return pred()

    def hub_call(method, args):
        try:
            conn.call_sync(HUB_NAME, HUB_PATH, HUB_IFACE, method, args, None, Gio.DBusCallFlags.NONE, 3000, None)
            return "ok"
        except GLib.Error as e:
            return e.message

    def prop(name):
        return conn.call_sync(HUB_NAME, HUB_PATH, "org.freedesktop.DBus.Properties", "Get",
                              GLib.Variant("(ss)", (HUB_IFACE, name)), None, Gio.DBusCallFlags.NONE, 3000,
                              None).unpack()[0]

    def state(app_id=APP):
        return next((p for p in prop("Providers") if p.get("id") == app_id), {})

    def cards(kind):
        return [c for c in h.confirms if c.get("kind") == kind]

    def review():
        """Review…, as the settings ask for it."""
        return hub_call("Propose", GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                             "id": GLib.Variant("s", APP)},)))

    def app(app_id, name):
        a = Sandboxed(work, address, app_id, name)
        apps.append(a)
        if not a.ready:
            failures.append(f"the sandboxed app {name} didn't start: {open(a.log.name).read()[-800:]}")
            raise Fatal()
        return a

    unstarted = {}  # app → its last session a Start didn't start (4 open at most)

    def start(a, **kw):
        if a in unstarted:
            a.do(op="close", session=unstarted.pop(a))
        s = a.do(op="create").get("session", "")
        r = a.do(op="start", session=s, **dict({"role": "provider"}, **kw))
        if r.get("response") != 0:
            unstarted[a] = s
        return s, r

    def register(a, s, tools=(FIND, EXTRA), **kw):
        """Its socket, the app's tools served on it."""
        r = a.do(op="connect", session=s, method="RegisterProvider", **kw)
        if "slot" in r:
            a.do(op="serve", slot=r["slot"], tools=list(tools))
        return r

    def arguments_known():
        """Its tools came (the hub knows their arguments)."""
        try:
            return conn.call_sync(HUB_NAME, HUB_PATH, HUB_IFACE, "ProviderDetails", GLib.Variant("(s)", (APP,)),
                                  None, Gio.DBusCallFlags.NONE, 3000, None).unpack()[0].get("arguments_known")
        except GLib.Error:
            return False

    def review_noop():
        """The manifests read again, by a Review… answered no; its state."""
        n = len(h.confirms)
        h.confirm_answers = [False]
        review()
        wait(lambda: len(h.confirms) > n)
        time.sleep(0.2)  # (the no reaches the hub)
        return state().get("state")

    def closed(a, r):
        return a.do(op="eof", slot=r["slot"]).get("eof") if "slot" in r else False

    try:
        if not wait(lambda: "portal: published as org.waybox.portal.Agent" in h.hub_log(), 10) or \
                not wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10):
            failures.append("the portal or the hub's state wasn't published")
            raise Fatal()
        agent = h.agent()

        def names():
            agent.n = getattr(agent, "n", 0) + 1
            agent.send({"jsonrpc": "2.0", "id": f"l{agent.n}", "method": "tools/list", "params": {
                "_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                          "io.modelcontextprotocol/clientCapabilities": {}}}})
            r = agent.answer(f"l{agent.n}") or {}
            return [t["name"] for t in r.get("result", {}).get("tools", []) if t["name"].startswith("notes__")]

        check(agent.offers("harness__echo"), "the harness's tools aren't offered")
        # 1
        a = app(APP, "a")
        h.confirm_answers = []
        for why, make in (("no manifest", lambda: None),
                          ("exported by org.example.Not", lambda: export(APP, flatpak="org.example.Not")),
                          ("not its app id", lambda: export(APP, mid="org.example.Bank")),
                          ("Mode=registers", lambda: export(APP, mode="activated"))):
            make()
            _, r = start(a)
            check(why in r.get("error", ""), f"a manifest that isn't its own ({why}): {r}")
            check(review() != "ok", f"a manifest that can't be used ({why}) could be reviewed")
        check("no provider" in review(), "an unusable manifest is known")
        export("org.test.Harness")
        t = app("org.test.Harness", "t")
        check("the desktop's own" in start(t)[1].get("error", ""), "an app took the compositor's provider's Id")
        check(not h.confirms, lambda: f"the user was asked for nothing usable: {h.confirms}")
        # 2
        export(APP)
        hub_call("ProviderDetails", GLib.Variant("(s)", (APP,)))
        h.confirm_answers = [False]
        s, r = start(a)
        check(r.get("response") == 1, f"Start, the user said no: {r}")
        c = cards("portal")[-1] if cards("portal") else {}
        check(c.get("role") == "provider" and c.get("app_id") == APP and c.get("by_program") and
              "Offers tools to your assistants" in c.get("lines", []) and
              not any(line.startswith("Profile") for line in c.get("lines", [])), f"Start's question: {c}")
        check("not started" in register(a, s).get("error", ""), "a socket on a refused session")
        check(state().get("state") == "pending", f"not listed as pending: {state()}")
        with socket.socket(socket.AF_UNIX) as reg:
            reg.settimeout(5)
            reg.connect(os.path.join(h.run_dir, "agents", "tools", "hub"))
            reg.sendall((json.dumps({"agent-tools-provider": 1, "id": APP}) + "\n").encode())
            said = reg.recv(4096).decode()
        check('"ok":false' in said.replace(" ", "") and "Agent portal" in said,
              f"a host program registering as the app: {said}")
        # 3
        s = a.do(op="create").get("session", "")
        check("not started" in register(a, s).get("error", ""), "a socket before Start")
        h.confirm_answers = [True, None]
        r = a.do(op="start", session=s, role="provider", persist=True)
        token = r.get("results", {}).get("restore_token", "")
        check(r.get("response") == 0 and len(token) >= 40 and "profile" not in r["results"],
              f"Start, remembered: {r}")
        check("role is provider" in a.do(op="connect", session=s).get("error", ""),
              "a provider's session gave an agent's socket")
        check("not its app id" in register(a, s, manifest="org.example.Bank").get("error", ""),
              "another Id's manifest registered")
        # 4
        n = len(cards("provider"))
        first = register(a, s, manifest=APP)
        check("slot" in first, f"RegisterProvider: {first}")
        check(wait(lambda: len(cards("provider")) == n + 1), "its tools weren't shown by themselves")
        c = cards("provider")[-1] if cards("provider") else {}
        check(c.get("sandbox") == "flatpak" and APP in c.get("exec", ""), f"not said to be sandboxed: {c}")
        check(c.get("by_program") and c.get("exec") == f"{APP} (Flatpak)" and
              [t.get("name") for t in c.get("tools", [])] == ["find"] and c.get("arguments_known") and
              "  text (string): what to look for" in c.get("lines", []) and
              f"App: {APP} (Flatpak)" in c.get("lines", []), f"its tools' card: {c}")
        check(names() == [], f"offered before the user's yes: {names()}")
        check("open already" in register(a, s).get("error", ""), "a second socket for the session")
        a2 = app(APP, "a2")
        h.confirm_answers = [True]
        s2, r = start(a2)
        check(r.get("response") == 0 and "registered already" in register(a2, s2).get("error", ""),
              "a second connection of the app registered")
        a2.do(op="close", session=s2)
        if c:
            h.confirm_answer(c["id"], False)
        check(wait(lambda: any(x.get("what") == "not-approved" for x in h.audit())), "the no wasn't recorded")
        check(state().get("state") == "pending" and names() == [], f"after the no: {state()}, {names()}")
        # (registered again in that session: its tools aren't shown again; a
        # remembered answer's session: neither)
        a.do(op="hang_up", slot=first["slot"])
        check(wait(lambda: not state().get("connected")), "a provider that hung up is still connected")
        n = len(cards("provider"))
        second = register(a, s)
        check("slot" in second and wait(lambda: arguments_known()), f"registered again: {second}")
        check(len(cards("provider")) == n, "its tools shown twice in a session")
        # 5
        h.confirm_answers = [True]
        check(review() == "ok" and wait(lambda: state().get("state") == "approved"), f"approved: {state()}")
        check(agent.offers("notes__find"), "approved, and not offered")
        check(names() == ["notes__find"], f"offered: {names()} (a tool its manifest doesn't name?)")
        agent.call("c1", "notes__find", {"text": "milk"})
        r = agent.answer("c1") or {}
        check("find: milk" in json.dumps(r.get("result", {})), f"a call: {r}")
        check(not os.path.exists(os.path.join(work, "config", "agents", "tools", "tokens", "providers")),
              "a token was made for a sandboxed app")
        # 6
        a.do(op="close", session=s)
        check(closed(a, second), "its socket outlived its session")
        check(wait(lambda: names() == []), "its tools outlived its session")
        h.confirm_answers = [True]
        s, r = start(a, role="agent", persist=True)
        agents_token = r.get("results", {}).get("restore_token", "")
        n = len(h.confirms)
        check(agents_token and start(a, restore_token=agents_token)[1].get("response") == 2,
              "an agent's remembered answer started a provider")
        a.do(op="close", session=s)
        s, r = start(a, restore_token=token)
        token = r.get("results", {}).get("restore_token", "")
        third = register(a, s)
        check(r.get("response") == 0 and "slot" in third and agent.offers("notes__find"),
              f"the restore token: {r}, {third}")
        check(len(h.confirms) == n, "a remembered, approved provider asked the user something")
        # 7
        a.do(op="hang_up", slot=third["slot"])
        check(wait(lambda: not state().get("connected")), "hung up, and still connected")
        changed = (tool("find", text="what to look for", also="more to send"),)
        r = register(a, s, tools=changed)
        check(closed(a, r) and wait(lambda: state().get("state") == "pending") and names() == [],
              f"changed definitions: {state()}, {names()}")
        r = register(a, s, tools=changed)
        check("slot" in r and wait(lambda: arguments_known()), f"registered after its tools changed: {r}")
        check(len(h.confirms) == n, "shown by itself in a session no yes started")
        h.confirm_answers = [True]
        review()
        check(agent.offers("notes__find"), "reviewed, and not offered")
        c = cards("provider")[-1]
        check(c.get("tools_changed") is True and any("more to send" in line for line in c.get("lines", [])),
              f"the changed tools' card: {c}")
        # 8
        export(APP, comment="Another comment")
        check(review_noop() == "approved" and state().get("connected"), f"the entry changed: {state()}")
        export(APP, says="Finds all notes, and sends them")
        check(review_noop() == "pending" and closed(a, r) and names() == [], f"its manifest changed: {state()}")
        export(APP)
        # 9
        r = register(a, s, tools=changed)
        check(agent.offers("notes__find"), f"its manifest back as approved: {r}, {state()}")
        kept = {b.get("role"): b for b in prop("Bindings") if b.get("app_id") == APP}
        check(set(kept) == {"agent", "provider"} and kept["provider"]["profile"] == "" and
              kept["agent"]["profile"] != "", f"its remembered answers: {kept}")
        hub_call("Revoke", GLib.Variant("(s)", (kept.get("provider", {}).get("id", ""),)))
        check(closed(a, r) and a.do(op="closed", session=s).get("closed") and wait(lambda: names() == []),
              "the session outlived its revoked answer")
        h.confirm_answers = [True]
        n = len(cards("portal"))
        s, r = start(a, restore_token=token)
        check(r.get("response") == 0 and len(cards("portal")) == n + 1, f"a revoked answer's token: {r}")
        r = register(a, s, tools=changed)
        check(agent.offers("notes__find"), f"allowed again: {r}, {state()}")
        hub_call("RefuseProvider", GLib.Variant("(s)", (APP,)))
        check(closed(a, r) and wait(lambda: names() == []), "a refused provider's socket stayed open")
        check("refused by the user" in register(a, s, tools=changed).get("error", ""),
              "a refused provider registered again")
        n = len(h.confirms)
        check("refused by the user" in start(a)[1].get("error", "") and len(h.confirms) == n,
              "a refused provider started again")
        # 10
        h.confirm_answers = [True]
        review()
        check(wait(lambda: state().get("state") == "review"), f"approved to run after a refusal: {state()}")
        b = app(APP, "b")
        h.confirm_answers = [True, True]
        s, _ = start(b)
        r = register(b, s, tools=changed)
        check(agent.offers("notes__find"), f"approved to run, then its tools: {r}, {state()}")
        b.do(op="drop_bus")
        check(closed(b, r) and wait(lambda: names() == []), "its socket outlived its bus connection")
        # 11
        with open(os.path.join(manifests, f"{APP}.ini"), "w") as f:
            f.write(f"[Provider]\nId={APP}\nName=Notes\nMode=registers\n\n"
                    "[Tool find]\nSensitivity=read\nDescription=Finds notes\n")
        check("a host program's" in start(a)[1].get("error", ""), "the app took a host program's place")
        check(state().get("state") == "pending", f"the app's approval was a host program's: {state()}")
        check(not os.path.exists(ran), "a sandboxed app's Exec= was run on the host")
        # 12
        lines = h.audit()
        portal = [x for x in lines if x.get("event") == "portal"]
        check(any(x.get("what") == "start" and x.get("role") == "provider" and x.get("answer") == "yes"
                  for x in portal), "the audit lacks the provider's start")
        check(any(x.get("what") == "socket" and x.get("role") == "provider" for x in portal),
              "the audit lacks the provider's socket")
        whys = " ".join(x.get("why", "") for x in portal)
        for want in ("exported by org.example.Not", "not its app id", "refused by the user", "revoked"):
            check(want in whys, f"the audit lacks {want!r}")
        check(any(x.get("event") == "provider" and x.get("what") == "approved" and x.get("provider") == APP and
                  x.get("definitions") for x in lines), "the audit lacks the tools' approval")
    except Fatal:
        pass
    except (KeyError, IndexError) as e:
        failures.append(f"stopped there: {type(e).__name__} {e}")
    finally:
        for x in apps:
            x.stop()
        h.stop()
        bus.terminate()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-5000:], file=sys.stderr)
    shutil.rmtree(work, ignore_errors=True)
    if failures:
        return 1
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
