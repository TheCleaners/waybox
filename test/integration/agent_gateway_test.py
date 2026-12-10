#!/usr/bin/env python3
"""Integration test: how many tools an agent sees (doc/agent-tools.md, "How
many tools an agent sees"), in the hub, with a stand-in compositor
(agent_harness.py) whose own tools are the first layer and which hosts a
provider of four more, approved, on a private session bus. Preset=trusted;
the hosted provider's note at ask, wipe off.

1. listed: the compositor's tools and the gateway's three; not the
   provider's (left to the gateway); the Agents property says how many of
   each;
2. tools__search: by words (any case), each found marked listed or not;
   an empty query finds every tool the agent may call, never one at off;
3. tools__describe: a tool's definition (its schema; one at ask marked);
   one at off or none: unknown, as for a direct call;
4. tools__call: the tool's own call: its result and provenance, the audit
   naming the real tool; one at ask asks, naming it; one at off, a
   gateway tool and arguments not an object refused; a tool left to the
   gateway called by its name directly: the same call;
5. [Profile trusted] List= naming the provider, in the user's file: the
   agent told its list changed (tools/list_changed), the provider's tools
   listed, the gateway's not (nothing left);
6. MaxListedTools (a distribution's 5, with List=all): the first five in
   order, the gateway's three among them; the user's file raises it (a
   choice, not a guard: taken).

Usage: agent_gateway_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness, META
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: python3-gi not found", file=sys.stderr)
    sys.exit(77)
import wbtest

NAME, PATH, IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"
HID = "org.test.Harness.script.tidy"
GATEWAY = {"tools__search", "tools__describe", "tools__call"}
MANIFEST = (f"[Provider]\nVersion=1\nId={HID}\nName=tidy\nMode=hosted\n"
            "Script=/home/someone/.config/waybox/tidy.lua\nScriptDigest=sha256:aa\n"
            "Description=Tools from the Lua script tidy.lua\n\n"
            "[Tool hello]\nSensitivity=read\nUntrusted=no\nDescription=Says hello to someone\n\n"
            "[Tool note]\nTitle=Add a note\nSensitivity=act\nDescription=Adds a line to today's notes\n\n"
            "[Tool wipe]\nSensitivity=destroy\nDescription=Deletes every note\n\n"
            "[Tool weather]\nSensitivity=read\nDescription=Tells the WEATHER outside\n")
TOOLS = [{"name": "hello", "description": "x", "inputSchema": {
             "type": "object", "properties": {"who": {"type": "string"}}}},
         {"name": "note", "description": "x", "inputSchema": {"type": "object"}},
         {"name": "wipe", "description": "x", "inputSchema": {"type": "object"}},
         {"name": "weather", "description": "x", "inputSchema": {"type": "object"}}]


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentgateway-", dir="/tmp")
    try:
        return run(hub, xml, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(hub, xml, work):
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    system = os.path.join(sysdir, "settings.ini")
    levels = (f"[Agent Tools]\nPreset=trusted\n\n[Tool {HID} note]\nLevel=ask\n\n"
              f"[Tool {HID} wipe]\nLevel=off\n\n")
    with open(system, "w") as f:
        f.write(levels + "[Tunables]\nProposeRate=60\n")
    userdir = os.path.join(work, "config", "agents", "tools")
    os.makedirs(userdir)
    user = os.path.join(userdir, "settings.ini")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address},
                hosted=[(HID, MANIFEST)], list_all=False)
    h.hosted_tools[HID] = TOOLS
    failures = []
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

    def prop(name):
        try:
            r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                               GLib.Variant("(ss)", (IFACE, name)), None, Gio.DBusCallFlags.NONE, 3000, None)
            return r.unpack()[0]
        except GLib.Error:
            return []

    def state():
        return next((p for p in prop("Providers") if p.get("id") == HID), {})

    rids = iter(range(1000, 100000))

    def listed(agent):
        rid = next(rids)
        agent.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list", "params": {"_meta": META}})
        r = agent.answer(rid) or {}
        return [t["name"] for t in r.get("result", {}).get("tools", [])]

    def call(agent, name, args=None, timeout=10):
        rid = next(rids)
        agent.call(rid, name, args or {})
        r = agent.answer(rid, timeout) or {}
        return r.get("result") or r.get("error") or {}

    def text_of(r):
        return "".join(c.get("text", "") for c in r.get("content", []))

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        h.confirm_answers = [True, True]
        conn.call_sync(NAME, PATH, IFACE, "Propose",
                       GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                 "id": GLib.Variant("s", HID)},)),
                       None, Gio.DBusCallFlags.NONE, 3000, None)
        if not wait(lambda: state().get("state") == "approved" and state().get("connected")):
            failures.append(f"approving: {state()} {h.hub_log()[-800:]}")
        a = h.agent()
        # 1
        names = []
        if not wait(lambda: bool(names.extend(listed(a)) or True) and
                    GATEWAY <= set(names[-7:]) and len(names) >= 7):
            failures.append(f"listed: {names[-10:]}")
        now = listed(a)
        if sorted(now) != sorted(["harness__sleep", "harness__echo", "harness__zap", "harness__run"] +
                                 list(GATEWAY)):
            failures.append(f"the first layer and the gateway: {now}")
        agents = prop("Agents")
        mine = agents[0] if agents else {}
        if mine.get("listed") != 7 or mine.get("through_gateway") != 3:
            failures.append(f"Agents' counts: {mine}")
        # 2
        r = call(a, "tools__search", {"query": "weather OUTSIDE"})
        found = r.get("structuredContent", {}).get("tools", [])
        if [t.get("name") for t in found] != ["tidy__weather"] or found[0].get("listed") is not False or \
                "tidy__weather: Tells the WEATHER outside" not in text_of(r):
            failures.append(f"search weather: {r}")
        r = call(a, "tools__search", {"query": "", "limit": 50})
        everything = {t.get("name"): t for t in r.get("structuredContent", {}).get("tools", [])}
        if set(everything) != {"harness__sleep", "harness__echo", "harness__zap", "harness__run",
                               "tidy__hello", "tidy__note", "tidy__weather"} or \
                everything.get("harness__echo", {}).get("listed") is not True or \
                everything.get("tidy__note", {}).get("title") != "Add a note":
            failures.append(f"search everything: {sorted(everything)} {r}")
        r = call(a, "tools__search", {"query": "", "limit": 2})
        if len(r.get("structuredContent", {}).get("tools", [])) != 2 or \
                r.get("structuredContent", {}).get("matched") != 7 or "5 more match" not in text_of(r):
            failures.append(f"search's limit: {r}")
        if not call(a, "tools__search", {"query": 5}).get("isError"):
            failures.append("search with a query not a string wasn't refused")
        # 3
        r = call(a, "tools__describe", {"name": "tidy__hello"})
        if r.get("structuredContent", {}).get("inputSchema", {}).get("properties") != {"who": {"type": "string"}}:
            failures.append(f"describe hello: {r}")
        r = call(a, "tools__describe", {"name": "tidy__note"})
        if r.get("structuredContent", {}).get("_meta", {}).get("org.freedesktop.agent/asks") is not True:
            failures.append(f"describe note (at ask): {r}")
        for gone in ("tidy__wipe", "tidy__nothing", "tools__call"):
            r = call(a, "tools__describe", {"name": gone})
            if not r.get("isError") or "unknown tool" not in text_of(r):
                failures.append(f"describe {gone}: {r}")
        # 4
        r = call(a, "tools__call", {"name": "tidy__hello", "arguments": {"who": "you"}})
        prov = r.get("_meta", {}).get("org.freedesktop.agent/provenance", {})
        if text_of(r) != "ran hello" or prov.get("provider") != HID or prov.get("tool") != "hello" or \
                (HID, "hello", {"who": "you"}) not in h.hosted_calls:
            failures.append(f"call hello through the gateway: {r} {h.hosted_calls}")
        if not wait(lambda: any(l.get("event") == "call" and l.get("tool") == "hello" and
                                l.get("provider") == HID for l in h.audit())):
            failures.append(f"the audit doesn't name hello: {[l for l in h.audit() if l.get('event') == 'call']}")
        if any(l.get("event") == "call" and str(l.get("tool", "")).startswith("tools__") for l in h.audit()):
            failures.append("the audit names the gateway, not the tool")
        n = len(h.questions)
        rid = next(rids)
        a.call(rid, "tools__call", {"name": "tidy__note", "arguments": {}})
        if not wait(lambda: len(h.questions) > n) or h.questions[n].get("tool") != "note":
            failures.append(f"note (at ask) through the gateway didn't ask: {h.questions[n:]}")
        a.cancel(rid)
        for args, why in (({"name": "tidy__wipe"}, "unknown tool"), ({"name": "tools__search"}, "unknown tool"),
                          ({"name": "tidy__hello", "arguments": [1]}, "arguments: an object")):
            r = call(a, "tools__call", args)
            if not r.get("isError") or why not in text_of(r):
                failures.append(f"call {args}: {r}")
        if any(c[1] == "wipe" for c in h.hosted_calls):
            failures.append("wipe (off) ran")
        r = call(a, "tidy__weather")
        if text_of(r) != "ran weather":
            failures.append(f"a tool left to the gateway, called by name: {r}")
        # 5
        a.send({"jsonrpc": "2.0", "id": "sub", "method": "subscriptions/listen",
                "params": {"notifications": {"toolsListChanged": True}, "_meta": META}})
        a.wait(lambda ms: any(m.get("method") == "notifications/subscriptions/acknowledged" for m in ms), 5)
        with open(user, "w") as f:
            f.write(f"[Profile trusted]\nList={HID}\n")
        if not a.wait(lambda ms: any(m.get("method") == "notifications/tools/list_changed" for m in ms), 5):
            failures.append("List= changed: the agent wasn't told")
        now = listed(a)
        if sorted(now) != sorted(["harness__sleep", "harness__echo", "harness__zap", "harness__run",
                                  "tidy__hello", "tidy__note", "tidy__weather"]):
            failures.append(f"List= naming the provider: {now}")
        a.close()
        # 6
        with open(system, "w") as f:
            f.write(levels + "[Profile trusted]\nList=all\n\n[Tunables]\nProposeRate=60\nMaxListedTools=5\n")
        os.remove(user)
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        b = h.agent()
        now = []
        wait(lambda: state().get("connected") and bool(now.extend(listed(b)) or True) and len(now) > 0)
        now = listed(b)
        if len(now) != 5 or not GATEWAY <= set(now) or not all(n.startswith("harness__") for n in set(now) - GATEWAY):
            failures.append(f"MaxListedTools=5: {now}")
        b.close()
        with open(user, "w") as f:
            f.write("[Tunables]\nMaxListedTools=6\n")
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        b = h.agent()
        wait(lambda: state().get("connected"))
        now = listed(b)
        if len(now) != 6 or "MaxListedTools=6: raising a guard" in h.hub_log():
            failures.append(f"the user's MaxListedTools=6 (a choice): {now}")
        b.close()
    finally:
        h.stop()
        bus.terminate()
        bus.wait()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(h.hub_log()[-4000:], file=sys.stderr)
        return 1
    print("agent gateway: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
