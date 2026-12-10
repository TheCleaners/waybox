#!/usr/bin/env python3
"""Integration test: providers the compositor hosts (Waybox: Lua scripts'
tools; doc/agent-tools.md, "Scripts as providers"), in the hub, with a
stand-in compositor (agent_harness.py) that hosts one, on a private
session bus. Preset=trusted.

1. listed (ListProviders): pending; not opened; its tools offered to no
   agent; a manifest in the data folders with Mode=hosted is ignored;
2. Propose: the confirmation names the script (run by the compositor), the
   code it loaded ([Loads]) and each tool; approved to run: opened (OpenProvider); its tools shown for
   review, then approved: offered (`<script>__<tool>`) and called;
3. approved across a hub restart (pinned to the manifest's digest: the
   script's digest is in it): opened again, offered;
4. reloaded with the same manifest (ProvidersChanged, its socket closed):
   opened again, still offered; with its tools' definitions changed (an
   argument more): pending again, not offered;
5. approved again, then its script changed (another ScriptDigest): pending
   again, its tools gone, not opened again.

Usage: agent_hosted_providers_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import sys
import tempfile
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: python3-gi not found", file=sys.stderr)
    sys.exit(77)
import wbtest

NAME, PATH, IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"
HID = "org.test.Harness.script.tidy"
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def manifest(digest):
    return (f"[Provider]\nVersion=1\nId={HID}\nName=tidy\nMode=hosted\n"
            f"Script=/home/someone/.config/waybox/tidy.lua\nScriptDigest=sha256:{digest}\n"
            "Description=Tools from the Lua script tidy.lua\n\n"
            "[Loads]\nFile1=sha256:cc /home/someone/.config/waybox/lib/a b.lua\n\n"
            "[Tool hello]\nTitle=Say hello\nSensitivity=read\nReach=local\nUntrusted=no\n"
            "Description=Says hello to someone\n")


def tool(extra=None):
    props = {"who": {"type": "string", "description": "Whom to greet"}}
    props.update(extra or {})
    return [{"name": "hello", "description": "x",
             "inputSchema": {"type": "object", "properties": props}}]


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agenthosted-", dir="/tmp")
    try:
        return run(hub, xml, work)
    finally:
        shutil.rmtree(work, ignore_errors=True)


def run(hub, xml, work):
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n\n[Tunables]\nProposeRate=60\n")
    data = os.path.join(work, "data", "agents", "tools")
    os.makedirs(data)
    with open(os.path.join(data, "org.example.Planted.ini"), "w") as f:
        f.write("[Provider]\nVersion=1\nId=org.example.Planted\nMode=hosted\n\n"
                "[Tool x]\nSensitivity=read\nDescription=x\n")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address},
                hosted=[(HID, manifest("aa" * 32))])
    h.hosted_tools[HID] = tool()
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
        r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                           GLib.Variant("(ss)", (IFACE, name)), None, Gio.DBusCallFlags.NONE, 3000, None)
        return r.unpack()[0]

    def propose():
        try:
            conn.call_sync(NAME, PATH, IFACE, "Propose",
                           GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                     "id": GLib.Variant("s", HID)},)),
                           None, Gio.DBusCallFlags.NONE, 3000, None)
            return "ok"
        except GLib.Error as e:
            return e.message

    def state():
        try:
            return next((p for p in prop("Providers") if p.get("id") == HID), {})
        except GLib.Error:
            return {}  # (no hub on the bus just now: a restart)

    rids = iter(range(1000, 100000))

    def offered(agent):
        rid = next(rids)
        agent.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list", "params": {"_meta": META}})
        r = agent.answer(rid) or {}
        return {t["name"]: t for t in r.get("result", {}).get("tools", [])}

    def cards():
        return [c for c in h.confirms if c.get("kind") == "provider"]

    def approve_both():
        """Approved to run, then its tools approved as shown."""
        n = len(cards())
        h.confirm_answers = [True, True]
        propose()
        if not wait(lambda: len(cards()) >= n + 2 and state().get("state") == "approved"):
            failures.append(f"approving: {state()} {h.hub_log()[-800:]}")

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        # 1
        if not wait(lambda: state().get("state") == "pending"):
            failures.append(f"a hosted provider isn't listed as pending: {state()}")
        time.sleep(0.5)
        if h.opened:
            failures.append(f"a pending hosted provider was opened: {h.opened}")
        a = h.agent()
        if any(n.startswith("tidy__") for n in offered(a)):
            failures.append("a pending hosted provider's tools were offered")
        if "Mode=hosted: only the compositor names those" not in h.hub_log() or \
                any(p.get("id") == "org.example.Planted" for p in prop("Providers")):
            failures.append("a data folder's Mode=hosted manifest wasn't ignored")
        # 2
        approve_both()
        first = cards()[0] if cards() else {}
        lines = first.get("lines", [])
        if "Script: /home/someone/.config/waybox/tidy.lua (run by the compositor)" not in lines or \
                "Loads: /home/someone/.config/waybox/lib/a b.lua" not in lines or \
                "Tool hello (read): Says hello to someone" not in lines:
            failures.append(f"the confirmation: {lines}")
        if first.get("hosted") is not True or first.get("exec") != "/home/someone/.config/waybox/tidy.lua" or \
                first.get("loads") != ["/home/someone/.config/waybox/lib/a b.lua"]:
            failures.append(f"the confirmation's fields: {first}")
        if h.opened[:1] != [HID]:
            failures.append(f"approved: not opened: {h.opened}")
        if not wait(lambda: "tidy__hello" in offered(a)):
            failures.append(f"approved: its tool not offered: {sorted(offered(a))}")
        rid = next(rids)
        a.call(rid, "tidy__hello", {"who": "you"})
        r = a.answer(rid) or {}
        if r.get("result", {}).get("content", [{}])[0].get("text") != "ran hello" or \
                (HID, "hello", {"who": "you"}) not in h.hosted_calls:
            failures.append(f"calling it: {r} {h.hosted_calls}")
        # 3
        a.close()
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        a = h.agent()
        if not wait(lambda: state().get("state") == "approved" and "tidy__hello" in offered(a)):
            failures.append(f"after a hub restart: {state()}")
        # 4
        opens = len(h.opened)
        h.set_hosted([(HID, manifest("aa" * 32))])
        if not wait(lambda: len(h.opened) > opens and "tidy__hello" in offered(a)):
            failures.append(f"reloaded, the same: not opened again or not offered: {h.opened}")
        h.hosted_tools[HID] = tool({"loud": {"type": "boolean"}})
        h.set_hosted([(HID, manifest("aa" * 32))])
        if not wait(lambda: state().get("state") == "pending"):
            failures.append(f"its tools' definitions changed: not pending again: {state()}")
        if "tidy__hello" in offered(a):
            failures.append("its changed tools were offered")
        # 5
        approve_both()
        if not wait(lambda: "tidy__hello" in offered(a)):
            failures.append("approved again: not offered")
        opens = len(h.opened)
        h.set_hosted([(HID, manifest("bb" * 32))])
        if not wait(lambda: state().get("state") == "pending"):
            failures.append(f"its script changed: not pending again: {state()}")
        time.sleep(1.5)  # (past a reopening's delay, were there one)
        if "tidy__hello" in offered(a) or len(h.opened) != opens:
            failures.append(f"its script changed: still offered or opened: {h.opened[opens:]}")
        a.close()
    finally:
        h.stop()
        bus.terminate()
        bus.wait()
    if failures:
        for f in failures:
            print(f"FAIL: {f}", file=sys.stderr)
        print(h.hub_log()[-4000:], file=sys.stderr)
        return 1
    print("agent hosted providers: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
