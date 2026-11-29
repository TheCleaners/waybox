#!/usr/bin/env python3
"""Integration test: a provider's translations (doc/agent-tools.md,
"What's pinned"), with a stand-in compositor (agent_harness.py) and
echo_provider.py, the hub's languages set by LANGUAGE.

1. LANGUAGE=de: the cards show the German texts, each beside the text
   assistants read; approved (to run, then its tools), agents get the
   untranslated description;
2. a French translation changed: still approved (a language the user
   doesn't read asks nothing);
3. the German one changed: pending again;
4. the hub again with LANGUAGE=fr:de: still approved, "fr" listed as a
   new language; its card shows the French texts; approved, pinned with
   the rest (providers.ini's Languages), no new language listed.

Usage: agent_provider_languages_test.py <hub> <compositor interface XML>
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
HERE = os.path.dirname(os.path.abspath(__file__))
ID = "org.example.Echo"


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-providerlang-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n")
    tools = os.path.join(work, "data", "agents", "tools")
    os.makedirs(tools)
    manifest = os.path.join(tools, ID + ".ini")
    texts = {"de": "Gibt den Text zurück", "fr": "Renvoie le texte"}

    def write_manifest():
        with open(manifest, "w") as f:
            f.write(f"[Provider]\nVersion=1\nId={ID}\nName=Echo\nName[de]=Echo auf Deutsch\nMode=activated\n"
                    f"Exec={sys.executable} {os.path.join(HERE, 'echo_provider.py')}\n"
                    "Description=Echoes text back\n\n"
                    "[Tool echo]\nSensitivity=read\nDescription=Says the text back\n"
                    f"Description[de]={texts['de']}\nDescription[fr]={texts['fr']}\n\n"
                    "[Tool quit]\nSensitivity=destroy\nDescription=Ends the provider\n"
                    "Title=Quit it\nTitle[de]=Beenden\nTitle[fr]=Quitter\n")
    write_manifest()
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "LANGUAGE": "de"})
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

    def state():
        try:
            r = conn.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                               GLib.Variant("(ss)", (IFACE, "Providers")), None, Gio.DBusCallFlags.NONE,
                               3000, None)
            return next((p for p in r.unpack()[0] if p.get("id") == ID), {})
        except GLib.Error:
            return {}

    def cards():
        return [c for c in h.confirms if c.get("kind") == "provider"]

    def propose(answers):
        """Its card asked for; answered from `answers`; the cards shown."""
        n = len(cards())
        h.confirm_answers = list(answers)
        conn.call_sync(NAME, PATH, IFACE, "Propose",
                       GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                 "id": GLib.Variant("s", ID)},)),
                       None, Gio.DBusCallFlags.NONE, 3000, None)
        wait(lambda: len(cards()) >= n + len(answers))
        time.sleep(0.3)
        return cards()[n:]

    def restart():
        """The hub again (manifests read anew; ProposeRate counted anew)."""
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)

    def asked_title(agent):
        """A call that asks (destroy, Preset=trusted), denied: its question's title."""
        n = len(h.questions)
        h.answers = ["deny"]
        r = next(rid)
        agent.call(r, "echo__quit", {})
        agent.answer(r)
        return h.questions[n].get("tool_title") if len(h.questions) > n else None

    rid = iter(range(1, 100000))

    def offered(agent):
        r = next(rid)
        agent.send({"jsonrpc": "2.0", "id": r, "method": "tools/list",
                    "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                         "io.modelcontextprotocol/clientCapabilities": {}}}})
        return {t["name"]: t for t in (h_agent.answer(r) or {}).get("result", {}).get("tools", [])}

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        h_agent = h.agent()
        # 1
        shown = propose([True, True])
        lines = shown[0].get("lines", []) if shown else []
        if shown and shown[0].get("name") != "Echo auf Deutsch":
            failures.append(f"the card's fields, in German: {shown[0].get('name')}")
        if "Provider: Echo auf Deutsch (org.example.Echo)" not in lines or \
                f"Tool echo (read): {texts['de']}" not in lines or \
                "  (assistants read: Says the text back)" not in lines or \
                any(texts["fr"] in l for l in lines):
            failures.append(f"the card, in German: {lines}")
        if not wait(lambda: state().get("state") == "approved"):
            failures.append(f"not approved: {state()}")
        echo = {}
        wait(lambda: bool(echo.update(offered(h_agent)) or "echo__echo" in echo))
        if echo.get("echo__echo", {}).get("description") != "Says the text back":
            failures.append(f"agents didn't get the untranslated description: {echo.get('echo__echo')}")
        if (t := asked_title(h_agent)) != "Beenden":
            failures.append(f"a question's title, in German: {t}")
        # 2
        texts["fr"] = "Renvoie le texte, autrement"
        write_manifest()
        restart()
        if not wait(lambda: state().get("state") == "approved"):
            failures.append(f"a French translation changed: not approved any more: {state()}")
        # 3
        texts["de"] = "Gibt den Text anders zurück"
        write_manifest()
        restart()
        if not wait(lambda: state().get("state") == "pending"):
            failures.append(f"the German translation changed: not pending again: {state()}")
        propose([True, True])
        if not wait(lambda: state().get("state") == "approved"):
            failures.append(f"approved again: {state()}")
        # 4
        h_agent.close()
        h.env["LANGUAGE"] = "fr:de"
        restart()
        if not wait(lambda: state().get("state") == "approved" and state().get("new_languages") == ["fr"]):
            failures.append(f"a language taken up later: {state()}")
        h_agent = h.agent()
        wait(lambda: "echo__quit" in offered(h_agent))
        if (t := asked_title(h_agent)) != "Beenden":
            failures.append(f"a question's title, before French was reviewed: {t} (only pinned ones shown)")
        shown = propose([True])
        lines = shown[0].get("lines", []) if shown else []
        if not lines or "Its translations in fr" not in lines[0] or \
                f"Tool echo (read): {texts['fr']}" not in lines:
            failures.append(f"the card for French: {lines}")
        if not wait(lambda: "new_languages" not in state()) or state().get("state") != "approved":
            failures.append(f"French reviewed: {state()}")
        if (t := asked_title(h_agent)) != "Quitter":
            failures.append(f"a question's title, French reviewed: {t}")
        ini = open(os.path.join(h.state_dir, "agents", "tools", "providers.ini")).read()
        if "Languages=" not in ini or "fr;" not in ini or "de;" not in ini:
            failures.append(f"the languages weren't pinned: {ini}")
    finally:
        h.stop()
        bus.terminate()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-3000:], file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
