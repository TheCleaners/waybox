#!/usr/bin/env python3
"""Integration test: other programs' providers (doc/agent-tools.md, "The
manifest", "Existing MCP servers as providers", "Identity"), activated by
the hub, on a private session bus, with a stand-in compositor
(agent_harness.py). The provider is echo_provider.py, a plain stdio MCP
server, behind a manifest naming two of its three tools. Preset=trusted.

1. installed, not yet approved: listed as pending; started by no one; its
   tools offered to no agent;
2. Propose (kind provider): the compositor's confirmation shows the
   program and each manifest tool with its sensitivity; refused: still
   pending;
3. approved: started; echo offered (the manifest's description, not its
   live one) and called; extra, not in the manifest, never offered;
   arguments that don't fit echo's schema: refused (invalid params), not
   sent; its live description, other than the manifest's, ignored and
   logged; an error that echoes a secret argument (Secret=text): the
   agent gets it as is, the audit redacted;
4. its program ends (quit): started again;
4b. only its live description changed (agents get the manifest's): still
   approved; its tools' definitions changed (an argument more, the manifest the
   same): pending again, stopped, not offered; its card says its tools
   changed; approved again: offered;
5. approved across a hub restart (pinned to the manifest's digest);
6. its manifest changed: pending again, stopped, its tools gone;
6b. the manifest changed again while its confirmation is up: the yes
   approves nothing (it was for the manifest shown);
7. RefuseProvider: refused, stopped; a Propose for an unknown id refused.

Usage: agent_providers_test.py <hub> <compositor interface XML>
"""
import json
import os
import shutil
import signal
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


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentproviders-", dir="/tmp")
    bus, address = wbtest.private_bus(work)
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n\n[Tunables]\nProposeRate=60\n")  # (the limit itself: agent_state_test)
    tools = os.path.join(work, "data", "agents", "tools")
    os.makedirs(tools)
    manifest = os.path.join(tools, "org.example.Echo.ini")
    pids = os.path.join(work, "echo-pids")

    def write_manifest(extra=""):
        with open(manifest, "w") as f:
            f.write(f"[Provider]\nVersion=1\nId=org.example.Echo\nName=Echo\nMode=activated\n"
                    f"Exec={sys.executable} {os.path.join(HERE, 'echo_provider.py')}\n"
                    f"Description=Echoes text back\nIcon=echo-icon\n{extra}\n"
                    "[Tool echo]\nSensitivity=read\nSecret=text\nDescription=Says the text back\n\n"
                    "[Tool quit]\nSensitivity=read\nDescription=Ends the provider\n")
    write_manifest()
    variant = os.path.join(work, "echo-variant")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "ECHO_PIDS": pids,
                                           "ECHO_VARIANT": variant})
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

    def call(method, args=None):
        try:
            conn.call_sync(NAME, PATH, IFACE, method, args, None, Gio.DBusCallFlags.NONE, 3000, None)
            return "ok"
        except GLib.Error as e:
            return e.message

    def propose(**change):
        return call("Propose", GLib.Variant("(a{sv})", ({k: GLib.Variant("s", v) for k, v in change.items()},)))

    def echo_state():
        try:
            return next((p for p in prop("Providers") if p.get("id") == "org.example.Echo"), {})
        except GLib.Error:
            return {}  # (no hub on the bus just now: a restart)

    def started():
        return len(open(pids).read().split()) if os.path.exists(pids) else 0

    rids = iter(range(1000, 100000))

    def fresh_tools(agent):
        return tools_of(agent, next(rids))  # (a new request each time: answers are kept by id)

    def tools_of(agent, rid):
        agent.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list",
                    "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                         "io.modelcontextprotocol/clientCapabilities": {}}}})
        r = agent.answer(rid) or {}
        return {t["name"]: t for t in r.get("result", {}).get("tools", [])}

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        # (the compositor's own: built in; a program's: not)
        listed = {}
        wait(lambda: bool(listed.update({p.get("id"): p for p in prop("Providers")}) or
                          "org.test.Harness" in listed))
        if listed.get("org.test.Harness", {}).get("builtin") is not True or \
                "builtin" in listed.get("org.example.Echo", {}):
            failures.append(f"built in, or not: {listed}")
        # 1
        if echo_state().get("state") != "pending":
            failures.append(f"a new provider isn't pending: {echo_state()}")
        time.sleep(0.5)
        if started() != 0:
            failures.append("a pending provider was started")
        a = h.agent()
        if any(n.startswith("echo__") for n in tools_of(a, 1)):
            failures.append("a pending provider's tools were offered")
        # 2
        h.confirm_answers = [False]
        if propose(kind="provider", id="org.example.Echo") != "ok":
            failures.append("Propose provider refused")
        if not wait(lambda: any(c.get("kind") == "provider" for c in h.confirms)):
            failures.append("the provider wasn't sent to be confirmed")
        else:
            lines = [c for c in h.confirms if c.get("kind") == "provider"][-1].get("lines", [])
            if not any(l.startswith("Program: ") and "echo_provider.py" in l for l in lines) or \
                    "Tool echo (read): Says the text back" not in lines:
                failures.append(f"the provider's confirmation: {lines}")
        time.sleep(0.4)
        if echo_state().get("state") != "pending" or started() != 0:
            failures.append(f"not approved, yet: {echo_state()}")
        # 2b: Review… clicked again while its card is up: not refused, nothing
        # new shown; the stop key drops the card: asked again, shown anew
        h.confirm_answers = [None]
        cards = len([c for c in h.confirms if c.get("kind") == "provider"])
        replies = [propose(kind="provider", id="org.example.Echo") for _ in range(5)]
        # (the card reaches the harness on its own thread, after the reply)
        wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) >= cards + 1)
        time.sleep(0.4)  # (time for a second one to show, were there one)
        shown = len([c for c in h.confirms if c.get("kind") == "provider"]) - cards
        if replies != ["ok"] * 5 or shown != 1:
            failures.append(f"repeated Review… with its card up: {replies}, {shown} cards")
        if h.hub_log().count("propose provider org.example.Echo: its card is up already") < 4:
            failures.append("repeated Review… with its card up was counted against ProposeRate")
        h.set_stopped(True)
        wait(lambda: "changed AssistantsStopped=true" in h.hub_log())
        h.set_stopped(False)
        h.confirm_answers = [False]
        propose(kind="provider", id="org.example.Echo")
        if not wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) == cards + 2):
            failures.append("after the stop key dropped its card, Review… showed nothing")
        time.sleep(0.4)  # (its "Not Now" in: the card gone before the next Review…)
        # 3: approved to run; its tools shown (their arguments) before any is offered
        h.confirm_answers = [True, None]
        n = len([c for c in h.confirms if c.get("kind") == "provider"])
        propose(kind="provider", id="org.example.Echo")
        if not wait(lambda: echo_state().get("state") == "review" and echo_state().get("connected")):
            failures.append(f"approved to run: not started for review: {echo_state()} {h.hub_log()[-800:]}")
        if not wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) >= n + 2):
            failures.append("its tools weren't shown for review")
        else:
            review = [c for c in h.confirms if c.get("kind") == "provider"][-1]
            first = [c for c in h.confirms if c.get("kind") == "provider"][n]
            # (as fields: the manifest's before it ran; its arguments after)
            if first.get("arguments_known") is not False or \
                    sorted(t.get("name") for t in first.get("tools", [])) != ["echo", "quit"] or \
                    "echo_provider.py" not in first.get("exec", ""):
                failures.append(f"the first card's fields: {first}")
            echo_tool = next((t for t in review.get("tools", []) if t.get("name") == "echo"), {})
            if review.get("arguments_known") is not True or echo_tool.get("sensitivity") != "read" or \
                    [(a.get("name"), a.get("type"), a.get("description")) for a in echo_tool.get("arguments", [])] \
                    != [("text", "string", "what to say back")]:
                failures.append(f"the review card's fields: {review}")
            # (an argument by reference: shown as what it refers to; what the hub
            # doesn't check, named)
            quit_tool = next((t for t in review.get("tools", []) if t.get("name") == "quit"), {})
            if [(a.get("name"), a.get("type"), a.get("description")) for a in quit_tool.get("arguments", [])] \
                    != [("when", "string", "when to end")] or quit_tool.get("unchecked") != "format" or \
                    "unchecked" in echo_tool:
                failures.append(f"a referenced argument, the unchecked: {quit_tool} {echo_tool}")
            try:
                d = conn.call_sync(NAME, PATH, IFACE, "ProviderDetails", GLib.Variant("(s)", ("org.example.Echo",)),
                                   None, Gio.DBusCallFlags.NONE, 3000, None).unpack()[0]
                if d.get("state") != "review" or d.get("icon") != "echo-icon" or \
                        [t.get("name") for t in d.get("tools", [])] != ["echo", "quit"]:
                    failures.append(f"ProviderDetails: {d}")
            except GLib.Error as e:
                failures.append(f"ProviderDetails: {e.message}")
            if "no provider" not in call("ProviderDetails", GLib.Variant("(s)", ("org.example.Nothing",))):
                failures.append("ProviderDetails of an unknown provider wasn't refused")
            if not any(p.get("icon") == "echo-icon" for p in prop("Providers")):
                failures.append("Providers doesn't give the icon")
            lines = review.get("lines", [])
            if "  text (string): what to say back" not in lines or \
                    not any("as assistants will read them" in l for l in lines):
                failures.append(f"the review card: {lines}")
            if any(n.startswith("echo__") for n in fresh_tools(a)):
                failures.append("tools offered before their review")
            # 3b: its tools change while their card is up: a yes pins nothing; shown again
            with open(variant, "w") as f:
                f.write("2\n")
            echo_pid = int(open(pids).read().split()[-1])
            os.kill(echo_pid, signal.SIGTERM)  # (the provider this test started, by its own record)
            wait(lambda: started() >= 2 and echo_state().get("connected"))
            wait(lambda: h.hub_log().count("its tools are waiting for the user's review") >= 2)
            with open(variant, "w") as f:
                f.write("\n")
            h.confirm_answer(review["id"], True)
            if not wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) >= n + 3):
                failures.append("tools changed while shown: not shown again")
            else:
                again = [c for c in h.confirms if c.get("kind") == "provider"][-1]
                if echo_state().get("state") != "review" or "  loud (boolean): shout it" not in again["lines"]:
                    failures.append(f"tools changed while shown: pinned anyway: {echo_state()} {again['lines']}")
                os.kill(int(open(pids).read().split()[-1]), signal.SIGTERM)
                wait(lambda: started() >= 3 and echo_state().get("connected"))
                wait(lambda: h.hub_log().count("its tools are waiting for the user's review") >= 3)
                h.confirm_answer(again["id"], True)  # (changed again: shown a third time)
                wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) >= n + 4)
                review = [c for c in h.confirms if c.get("kind") == "provider"][-1]
                if any("loud" in l for l in review["lines"]):
                    failures.append(f"shown again, but not as they are now: {review['lines']}")
            h.confirm_answer(review["id"], True)
        if not wait(lambda: echo_state().get("state") == "approved"):
            failures.append(f"reviewed: not approved: {echo_state()}")
        wait(lambda: "org.example.Echo: 2 tools" in h.hub_log())
        offered = tools_of(a, 2)
        echo = offered.get("echo__echo")
        if echo is None or echo.get("description") != "Says the text back" or "echo__extra" in offered:
            failures.append(f"offered: {sorted(offered)} {echo}")
        if "extra: not in the manifest: refused" not in h.hub_log():
            failures.append("a tool not in the manifest wasn't refused (logged)")
        a.call(3, "echo__echo", {"text": "hello"})
        r = a.answer(3) or {}
        if "echo: hello" not in json.dumps(r):
            failures.append(f"echo: {r}")
        if "echo: its live description differs from the approved one: ignored" not in h.hub_log():
            failures.append("a live description other than the approved one wasn't logged")
        a.call(33, "echo__echo", {"text": "fail hunter2-x"})
        r = a.answer(33) or {}
        if "hunter2-x" not in r.get("error", {}).get("message", ""):
            failures.append(f"a provider's error: not the agent's as it is: {r}")
        ended = lambda: [l for l in h.audit() if l.get("event") == "call" and "error" in l]  # noqa: E731
        wait(lambda: bool(ended()))
        message = (ended() or [{}])[-1].get("error", {}).get("message", "")
        if "hunter2-x" in json.dumps(h.audit()) or message != "can't say '<redacted>' (<redacted>)":
            failures.append(f"a secret in a provider's error: not redacted in the audit: {message!r}")
        a.call(30, "echo__echo", {"text": 5})
        r = a.answer(30) or {}
        if r.get("error", {}).get("code") != -32602 or "text: a string" not in json.dumps(r):
            failures.append(f"arguments not fitting the schema: {r}")
        # (its pattern held too)
        a.call(31, "echo__echo", {"text": "hello!"})
        r = a.answer(31) or {}
        if r.get("error", {}).get("code") != -32602 or "not in the form it takes" not in json.dumps(r):
            failures.append(f"arguments not fitting the schema's pattern: {r}")
        a.call(32, "echo__quit", {"when": 5})
        r = a.answer(32) or {}
        if r.get("error", {}).get("code") != -32602 or "when: a string" not in json.dumps(r):
            failures.append(f"an argument by reference not held to it: {r}")
        # 4
        a.call(4, "echo__quit", {})
        a.answer(4)
        if not wait(lambda: started() >= 4 and echo_state().get("connected")):
            failures.append(f"an approved provider that ended wasn't started again: {started()}")
        # (connected comes before its tools are listed: a call then is refused, and it wouldn't quit)
        wait(lambda: "echo__echo" in fresh_tools(a))
        # 4b
        with open(variant, "w") as f:
            f.write("3\n")
        a.call(39, "echo__quit", {})
        a.answer(39)
        wait(lambda: started() >= 5 and echo_state().get("connected"))
        if not wait(lambda: "echo__echo" in fresh_tools(a)) or echo_state().get("state") != "approved":
            failures.append(f"a changed live description withdrew the approval: {echo_state()}")
        with open(variant, "w") as f:
            f.write("2\n")
        a.call(40, "echo__quit", {})
        a.answer(40)
        if not wait(lambda: echo_state().get("state") == "pending" and not echo_state().get("connected")):
            failures.append(f"changed definitions: not pending again: {echo_state()}")
        if any(n.startswith("echo__") for n in tools_of(a, 41)):
            failures.append("changed definitions still offered")
        h.confirm_answers = [True, True]  # (to run, then its tools)
        n = len([c for c in h.confirms if c.get("kind") == "provider"])
        propose(kind="provider", id="org.example.Echo")
        wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) > n)
        lines = [c for c in h.confirms if c.get("kind") == "provider"][n].get("lines", [])
        if not any("changed since you approved" in l for l in lines):
            failures.append(f"the card didn't say its tools changed: {lines}")
        if [c for c in h.confirms if c.get("kind") == "provider"][n].get("tools_changed") is not True:
            failures.append("the card's fields don't say its tools changed")
        if not wait(lambda: echo_state().get("state") == "approved" and echo_state().get("connected")) or \
                not wait(lambda: "echo__echo" in fresh_tools(a)):
            failures.append(f"approved again: not offered: {echo_state()}")
        # 5
        a.close()
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        if not wait(lambda: echo_state().get("state") == "approved" and started() >= 8):
            failures.append(f"approval not kept across a restart: {echo_state()}")
        # 6
        write_manifest("X-Changed=yes")
        propose(kind="provider", id="org.example.Echo")  # (a rescan: shown again, not answered)
        h.confirm_answers = [None]
        if not wait(lambda: echo_state().get("state") == "pending" and not echo_state().get("connected")):
            failures.append(f"a changed manifest isn't pending again: {echo_state()}")
        b = h.agent()
        if any(n.startswith("echo__") for n in tools_of(b, 5)):
            failures.append("a changed manifest's tools still offered")
        # 6b
        h.confirm_answers = []
        n = len([c for c in h.confirms if c.get("kind") == "provider"])
        propose(kind="provider", id="org.example.Echo")
        wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) > n)
        shown = [c for c in h.confirms if c.get("kind") == "provider"][-1]
        write_manifest("X-Changed=again")
        h.confirm_answer(shown["id"], True)
        time.sleep(0.6)
        if echo_state().get("state") != "pending" or '"changed-meanwhile"' not in json.dumps(h.audit()):
            failures.append(f"approved a manifest other than the one shown: {echo_state()}")
        # 6c: a program's own Propose (no activation token from the user's act):
        # its card says so; "don't ask again" for a minute mutes that program
        # by its bus connection: refused meanwhile, listed in Mutes (its
        # executable's name shown), never kept in a file; another program
        # (another connection) still asks; the program quits: its mute goes;
        # Unmute: it may ask again
        def connect():
            return Gio.DBusConnection.new_for_address_sync(
                address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

        def propose_from(c, pid="org.example.Echo"):
            try:
                c.call_sync(NAME, PATH, IFACE, "Propose", GLib.Variant("(a{sv})", (
                    {"kind": GLib.Variant("s", "provider"), "id": GLib.Variant("s", pid)},)),
                    None, Gio.DBusCallFlags.NONE, 3000, None)
                return "ok"
            except GLib.Error as e:
                return e.message

        def provider_cards():
            return len([c for c in h.confirms if c.get("kind") == "provider"])

        pushy = connect()
        n = provider_cards()
        h.confirm_answers = [(False, 60)]
        propose_from(pushy)
        wait(lambda: provider_cards() > n)
        if not [c for c in h.confirms if c.get("kind") == "provider"][-1].get("by_program"):
            failures.append("a program's own Propose: its card not marked so")
        me = pushy.get_unique_name()
        exe = os.path.basename(os.path.realpath(sys.executable))
        if not wait(lambda: [(m.get("key"), m.get("program")) for m in prop("Mutes")] == [(me, exe)]):
            failures.append(f"don't ask again: not in Mutes by its connection: {prop('Mutes')} ({me})")
        if "muted by the user" not in propose_from(pushy):
            failures.append("a muted program's Propose wasn't refused")
        mutes_ini = os.path.join(h.state_dir, "agents", "tools", "mutes.ini")
        if os.path.exists(mutes_ini) and me in open(mutes_ini).read():
            failures.append("a program's mute was kept in a file")
        # (another program, the same executable: not muted)
        n = provider_cards()
        h.confirm_answers = [False]
        if propose_from(conn) != "ok" or not wait(lambda: provider_cards() > n):
            failures.append("another program was muted along with it")
        time.sleep(0.4)
        pushy.close_sync(None)
        if not wait(lambda: not prop("Mutes")):
            failures.append(f"a program's mute outlived it: {prop('Mutes')}")
        pushy = connect()
        h.confirm_answers = [(False, 60)]
        n = provider_cards()
        propose_from(pushy)
        wait(lambda: provider_cards() > n)
        wait(lambda: bool(prop("Mutes")))
        call("Unmute", GLib.Variant("(s)", (pushy.get_unique_name(),)))
        h.confirm_answers = [False]
        if propose_from(pushy) != "ok" or prop("Mutes"):
            failures.append("Unmute: the program still refused")
        pushy.close_sync(None)
        time.sleep(0.4)
        # (the user's own click, its activation token passed: not marked a
        # program's; the same token again, or another process's: a program's)
        h.user_tokens = {"act-1": os.getpid(), "act-other": os.getpid() + 100000}
        for token, users in (("act-1", True), ("act-1", False), ("act-other", False)):
            h.confirm_answers = [False]
            n = len([c for c in h.confirms if c.get("kind") == "provider"])
            propose(kind="provider", id="org.example.Echo", activation_token=token)
            wait(lambda: len([c for c in h.confirms if c.get("kind") == "provider"]) > n)
            if bool([c for c in h.confirms if c.get("kind") == "provider"][-1].get("by_program")) == users:
                failures.append(f"activation token {token}: the user's own act should be {users}")
            time.sleep(0.4)
        h.user_tokens = {}
        # 7
        call("RefuseProvider", GLib.Variant("(s)", ("org.example.Echo",)))
        if not wait(lambda: echo_state().get("state") == "refused"):
            failures.append(f"RefuseProvider: {echo_state()}")
        if "no provider" not in propose(kind="provider", id="org.example.Nothing"):
            failures.append("Propose for an unknown provider wasn't refused")
        b.close()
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
