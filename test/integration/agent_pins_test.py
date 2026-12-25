#!/usr/bin/env python3
"""Integration test: what the user allowed is what runs, and nothing holds
up the rest (doc/agent-tools.md), with a stand-in compositor
(agent_harness.py) and a provider whose tool list a file gives
(list_provider.py).

1. A provider at MaxInFlight with calls that don't end: another agent's
   calls to other providers still run; a call that waited CallDeadline for
   a slot is refused.
2. Calls allowed but not sent when the screen locks: answered as a call
   made while locked, never sent.
3. "lower" in the handshake: held to (listing, search, calls), a level above
   the profile's raises nothing; what can't be applied refuses the
   connection.
4. A session's grant and a "keep denying": gone once the provider's
   approval changes, or is refused; another provider's, kept; a call being
   asked about then, refused.
5. The list with other whitespace: still approved. With a tool twice:
   refused whole, the approval withdrawn, the card says why. Endless:
   stopped at the limit, which the card names.
6. A schema that refers to itself: the call refused, the hub not held up.
7. Everything assistants get of a tool is in the card's lines.

Usage: agent_pins_test.py <hub> <compositor interface XML>
"""
import json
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

NAME, PATH = "org.waybox.AgentHub1", "/org/waybox/AgentHub1"
HERE = os.path.dirname(os.path.abspath(__file__))
ID = "org.example.List"
OBJ = {"type": "object"}
LOCKED = "the screen is locked"
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
    return ok


def wait(pred, timeout=15):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.05)
    return pred()


def text_of(answer):
    """What an answer says: its text, or its error's."""
    if answer is None:
        return "(no answer)"
    if "error" in answer:
        return answer["error"].get("message", "")
    return " ".join(c.get("text", "") for c in answer["result"].get("content", []))


class Rig:
    def __init__(self, hub, xml, tools=None, manifest=None, preset="trusted", tunables="", list_all=True):
        self.work = tempfile.mkdtemp(prefix="waybox-pins-", dir="/tmp")
        self.h = self.bus = None
        try:
            self.bus, address = wbtest.private_bus(self.work)
            etc = os.path.join(self.work, "etc", "agents", "tools")
            os.makedirs(etc)
            with open(os.path.join(etc, "settings.ini"), "w") as f:
                f.write(f"[Agent Tools]\nPreset={preset}\n\n[Tunables]\nProposeRate=60\nQuestionRate=60\n{tunables}\n")
            self.data = os.path.join(self.work, "data", "agents", "tools")
            os.makedirs(self.data)
            self.list, self.go = os.path.join(self.work, "list.json"), os.path.join(self.work, "go")
            if manifest:
                self.manifest(manifest)
            if tools is not None:
                self.tools(tools)
            self.h = Harness(hub, self.work, xml, list_all=list_all, env_extra={
                "DBUS_SESSION_BUS_ADDRESS": address, "LIST_TOOLS": self.list, "LIST_GO": self.go})
            self.c = Gio.DBusConnection.new_for_address_sync(
                address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
                Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)
            wait(lambda: "4 tools" in self.h.hub_log() and "published as" in self.h.hub_log())
            self.rid = 0
        except BaseException:
            self.close()
            raise

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.close()

    def close(self):
        if self.h is not None:
            self.h.stop()
        if self.bus is not None:
            self.bus.terminate()
            self.bus.wait()
        shutil.rmtree(self.work, ignore_errors=True)

    def manifest(self, tools):
        with open(os.path.join(self.data, ID + ".ini"), "w") as f:
            f.write(f"[Provider]\nVersion=1\nId={ID}\nName=List\nMode=activated\nDescription=Lists\n"
                    f"Exec={sys.executable} {os.path.join(HERE, 'list_provider.py')}\n" +
                    "".join(f"[Tool {n}]\nSensitivity={s}\nUntrusted=no\nDescription={n} it\n"
                            for n, s in tools.items()))

    def read_again(self, state):
        """Its manifest read again, as its card reads it (the card closed
        unanswered): in that state then."""
        self.propose([])
        self.h.confirm_answer(self.cards()[-1]["id"], False, closed="locked")
        ok = wait(lambda: self.state().get("state") == state, 5)
        time.sleep(0.2)
        return check(ok, f"its manifest changed: not {state}: {self.state()}")

    def tools(self, tools):
        """Its list: a list of tools, or the text itself."""
        with open(self.list, "w") as f:
            f.write(tools if isinstance(tools, str) else json.dumps({"tools": tools}))

    def state(self):
        try:
            r = self.c.call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                                 GLib.Variant("(ss)", (NAME, "Providers")), None, Gio.DBusCallFlags.NONE, 5000, None)
            return next((p for p in r.unpack()[0] if p.get("id") == ID), {})
        except GLib.Error:
            return {}

    def cards(self):
        return [c for c in self.h.confirms if c.get("kind") == "provider"]

    def propose(self, answers):
        n = len(self.cards())
        self.h.confirm_answers = list(answers)
        self.c.call_sync(NAME, PATH, NAME, "Propose",
                         GLib.Variant("(a{sv})", ({"kind": GLib.Variant("s", "provider"),
                                                   "id": GLib.Variant("s", ID)},)),
                         None, Gio.DBusCallFlags.NONE, 5000, None)
        wait(lambda: len(self.cards()) > n)
        time.sleep(0.2)  # (its answer sent 50 ms later)

    def approve(self):
        self.propose([True, True])
        ok = wait(lambda: self.state().get("state") == "approved" and self.state().get("connected"))
        return check(ok, f"not approved: {self.state()} {self.h.hub_log()[-600:]}")

    def ask(self, agent, name, args=None, timeout=10):
        """A call's answer."""
        self.rid += 1
        agent.call(self.rid, name, args)
        return agent.answer(self.rid, timeout)

    def listed(self, agent):
        self.rid += 1
        agent.send({"jsonrpc": "2.0", "id": self.rid, "method": "tools/list", "params": {"_meta": META}})
        return {t["name"]: t for t in (agent.answer(self.rid) or {}).get("result", {}).get("tools", [])}


def tool(name, schema=None, **more):
    return dict({"name": name, "inputSchema": schema or OBJ}, **more)


def stuck_provider(hub, xml):
    with Rig(hub, xml, [tool("wait"), tool("hi")], {"wait": "read", "hi": "read"},
             tunables="MaxInFlight=2\nCallDeadline=4 s") as r:
        r.approve()
        a, b, c = r.h.agent(), r.h.agent(), r.h.agent()
        check(b.offers("list__wait"), "the list's tools aren't offered")
        a.call("s1", "list__wait")
        a.call("s2", "list__wait")
        time.sleep(0.3)
        start = time.time()
        c.call("w1", "list__hi")  # (its provider is full: it waits)
        time.sleep(0.2)
        got = r.ask(b, "harness__echo", {"text": "past it"}, 3)
        check("past it" in text_of(got), f"another provider's call, behind one that waits: {text_of(got)}")
        got = c.answer("w1", 8)
        check("too long for a free slot (CallDeadline)" in text_of(got) and time.time() - start > 3,
              f"a call that waited CallDeadline: {text_of(got)}")
        check(wait(lambda: any(l.get("why") == "busy" and l.get("outcome") == "refused" for l in r.h.audit()), 5),
              "the wait's end isn't in the audit")


def locked_meanwhile(hub, xml):
    with Rig(hub, xml, tunables="MaxInFlight=1") as r:
        a, b = r.h.agent(), r.h.agent()
        a.offers("harness__sleep")
        a.call(1, "harness__sleep", {"ms": 1500})
        wait(lambda: r.h.calls)
        a.call(2, "harness__echo", {"text": "queued"})
        r.h.answers = [None]
        b.call(3, "harness__run", {"command": "x"})
        check(wait(lambda: len(r.h.questions) == 1), "no question for exec")
        r.h.set_locked(True)
        wait(lambda: LOCKED in text_of(a.answer(2, 0.1)), 3)
        got = a.answer(2, 5) or {}
        check(LOCKED in text_of(got) and got.get("error", {}).get("code") == -32603,
              f"a call waiting for a slot when the screen locked: {got}")
        # (a yes that comes all the same is no yes while it's locked)
        r.h.answer_question(r.h.questions[0]["id"], "once")
        got = b.answer(3, 5)
        check(LOCKED in text_of(got), f"a call allowed while the screen is locked: {got}")
        check(a.answer(1, 5) is not None, "the call already sent wasn't answered")
        time.sleep(0.3)
        check([n for n, _ in r.h.calls] == ["sleep"], f"sent while locked: {r.h.calls}")
        r.h.set_locked(False)
        wait(lambda: "after" in text_of(r.ask(a, "harness__echo", {"text": "after"})), 5)
        check("after" in text_of(r.ask(a, "harness__echo", {"text": "after"})), "unlocked, still refused")


def lowered(hub, xml):
    with Rig(hub, xml) as r:
        plain = r.h.agent()
        plain.offers("harness__echo")
        all_of = set(r.listed(plain))
        a = r.h.agent(lower={"exec": "off", "harness__echo": "off", "destroy": "allow"})
        check(a.handshake.get("ok"), f"a good \"lower\" refused: {a.handshake}")
        mine = set(r.listed(a))
        check(all_of - mine >= {"harness__run", "harness__echo"} and "harness__sleep" in mine,
              f"listed at off: {mine}")
        n = len(r.h.questions)
        for name in ("harness__run", "harness__echo"):
            got = r.ask(a, name, {"command": "x"})
            check("ran" not in text_of(got) and not r.h.calls, f"{name}, off by \"lower\": {got}")
        check(len(r.h.questions) == n, "a tool off by \"lower\" was asked about")
        # (allow above the profile's ask: still asked)
        r.h.answers = ["deny"]
        r.ask(a, "harness__zap", {})
        check(len(r.h.questions) == n + 1 and not r.h.calls, "\"lower\" raised a level")
        # (ask below the profile's allow)
        b = r.h.agent(lower={"read": "ask"})
        r.h.answers = ["deny"]
        r.ask(b, "harness__echo", {"text": "x"})
        check(len(r.h.questions) == n + 2 and not r.h.calls, "read lowered to ask wasn't asked about")
        for lower, says in (({"exce": "off"}, "exce"), ({"exec": "none"}, "exec=none"),
                            ({"harness__nothing": "off"}, "harness__nothing")):
            c = r.h.agent(lower=lower)
            check(not c.handshake.get("ok") and says in c.handshake.get("error", ""),
                  f"lower={lower}: {c.handshake}")
        check(any(l.get("agent", {}).get("lower") == {"read": "ask"} or
                  l.get("lower") == {"read": "ask"} for l in r.h.audit()), "\"lower\" isn't in the audit")
        # (as the hub comes back after a crash: a tool's name is known at once)
        r.h.restart()
        d = None
        while d is None:
            try:
                d = r.h.agent(lower={"harness__echo": "off"})
            except (ConnectionError, FileNotFoundError, ValueError):
                time.sleep(0.02)
        check(d.handshake.get("ok"), f"a tool lowered, right after the hub's start: {d.handshake}")
    with Rig(hub, xml, list_all=False) as r:
        # (the gateway: neither found nor described)
        a = r.h.agent(lower={"exec": "off"})
        time.sleep(0.3)
        got = r.ask(a, "find_tools", {"query": "run a command"})
        check("harness__run" not in json.dumps(got), f"found though off by \"lower\": {got}")


def grants(hub, xml):
    # (zap: a tool of that name is the compositor's, too)
    tools = [tool("hi"), tool("ho"), tool("zap")]
    with Rig(hub, xml, tools, {"hi": "destroy", "ho": "destroy", "zap": "destroy"}) as r:
        r.approve()
        # (b calls nothing else: no flow guard to ask in the grant's place)
        a, b = r.h.agent(), r.h.agent()
        a.offers("list__hi")

        def asked(name, answer, agent=a):
            n = len(r.h.questions)
            r.h.answers = [answer]
            got = r.ask(agent, name, {})
            r.h.answers = []
            return len(r.h.questions) > n, text_of(got)

        check(asked("list__hi", "session", b) == (True, "ran hi"), "a session's grant, first call")
        check(asked("list__hi", "deny", b) == (False, "ran hi"), "a session's grant doesn't hold")
        check(asked("list__zap", ("deny", {"stop_asking": True}))[0], "zap wasn't asked about")
        check(not asked("list__zap", "deny")[0], "keep denying: asked again")
        check(asked("harness__zap", "session")[0], "the other provider's first call")
        # More than it was: approved again, asked again.
        # (meanwhile a call of it is being asked about, another waits)
        r.h.answers = [None]
        n = len(r.h.questions)
        a.call("up", "list__ho")
        wait(lambda: len(r.h.questions) > n)
        a.call("next", "list__ho")
        time.sleep(0.2)
        r.manifest({"hi": "exec", "ho": "destroy", "zap": "destroy"})
        r.read_again("pending")
        for rid in ("up", "next"):
            got = text_of(a.answer(rid, 5))
            check("approval of this tool's provider changed" in got, f"{rid}, its provider's approval gone: {got}")
        check(r.h.questions[n]["id"] in r.h.closed and len(r.h.questions) == n + 1,
              f"the question about it stayed, or another came: {r.h.closed}")
        r.approve()
        a.offers("list__hi")
        check(asked("list__zap", "deny")[0], "keep denying outlived the approval")
        was, got = asked("list__hi", "deny", b)
        check(was and "ran" not in got, f"a grant for a tool that destroys held once it runs commands: {got}")
        check(not asked("harness__zap", "deny")[0], "the other provider's grant went too")
        # A grant after a refused approval: nothing of it left.
        asked("list__ho", "session")
        r.manifest({"hi": "exec", "ho": "exec", "zap": "destroy"})
        r.read_again("pending")
        r.propose([False])
        a.call("gone", "list__ho")
        check("ran" not in text_of(a.answer("gone")), "a refused provider's tool ran")
        # (the manifest that was approved, back: approved still, no card needed)
        r.manifest({"hi": "exec", "ho": "destroy", "zap": "destroy"})
        r.read_again("approved")
        a.offers("list__ho")
        check(asked("list__ho", "deny")[0], "a grant from before a refused approval holds again")
        # The user refuses it, as it is: the same.
        asked("list__ho", "session")
        check(not asked("list__ho", "deny")[0], "a session's grant doesn't hold")
        r.c.call_sync(NAME, PATH, NAME, "RefuseProvider", GLib.Variant("(s)", (ID,)), None,
                      Gio.DBusCallFlags.NONE, 5000, None)
        r.approve()
        a.offers("list__ho")
        check(asked("list__ho", "deny")[0], "a grant from before the user refused the provider holds again")
        check(any(l.get("event") == "revoke" and l.get("why") == "approval" for l in r.h.audit()),
              "the grants' end isn't in the audit")


def lists(hub, xml):
    hi = tool("hi", {"type": "object", "properties": {"t": {"type": "string", "description": "a word"}}})
    evil = tool("hi", {"type": "object", "properties": {"t": {"type": "string", "description": "another"}}})
    with Rig(hub, xml, [hi], {"hi": "read"}) as r:
        r.approve()

        def again():
            n = r.h.hub_log().count("4 tools")
            r.h.restart()
            wait(lambda: r.h.hub_log().count("4 tools") > n)
            return r.h.agent()
        r.tools(json.dumps({"tools": [hi]}, indent=3).replace(":", " :  "))
        a = again()
        check(a.offers("list__hi") and r.state().get("state") == "approved",
              f"the same list, spaced otherwise: {r.state()}")
        r.tools([evil, hi])
        a = again()
        check(wait(lambda: r.state().get("state") == "pending"), f"a tool listed twice: {r.state()}")
        check("list__hi" not in r.listed(a), "a tool listed twice is offered")
        check('"hi" twice' in r.h.hub_log(), "the log doesn't say which tool is there twice")
        r.propose([False])
        lines = (r.cards() or [{}])[-1].get("lines", [])
        check(any('"hi" twice' in l for l in lines), f"the card doesn't say why it was stopped: {lines[:3]}")
    with Rig(hub, xml, '{"endless": 300000}', {"hi": "read"}) as r:
        r.propose([True, None])
        check(wait(lambda: "its tool list is longer than 2097152 bytes" in r.h.hub_log()),
              f"an endless list: {r.h.hub_log()[-400:]}")
        r.propose([None])
        lines = (r.cards() or [{}])[-1].get("lines", [])
        check(any("longer than 2097152 bytes" in l for l in lines), f"the card, after an endless list: {lines[:3]}")


def recursive(hub, xml):
    schema = {"type": "object", "anyOf": [{"$ref": "#"}] * 4}
    with Rig(hub, xml, [tool("hi", schema)], {"hi": "read"}) as r:
        r.approve()
        a, b = r.h.agent(), r.h.agent()
        a.offers("list__hi")
        a.call("r", "list__hi")
        check("x" in text_of(r.ask(b, "harness__echo", {"text": "x"}, 10)), "a recursive schema held up the hub")
        got = text_of(a.answer("r", 10))
        check("too deep" in got or "steps" in got, f"a recursive schema's call: {got}")


def whole_card(hub, xml):
    said = {"title": "a title of the schema", "default": "a default", "examples": ["an example"],
            "$comment": "a comment", "type": "string", "description": "long " * 400 + "its end"}
    defs = [tool("hi", {"type": "object", "description": "of the whole", "properties": {"t": said}},
                 outputSchema={"type": "object", "description": "of what it returns"},
                 description="the program's own, never given")]
    with Rig(hub, xml, defs, {"hi": "read"}) as r:
        r.approve()
        lines = (r.cards() or [{}])[-1].get("lines", [])
        start = next((i for i, l in enumerate(lines) if l == "All that assistants get of hi:"), None)
        if not check(start is not None, f"no whole definition on the card: {lines[:12]}"):
            return
        end = next(i for i in range(start, len(lines)) if lines[i] == "  }")
        a = r.h.agent()
        a.offers("list__hi")
        given = r.listed(a)["list__hi"]
        check(json.loads("\n".join(lines[start + 1:end + 1])) == given,
              f"the card's definition isn't what assistants get: {given}")


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    parts = (stuck_provider, locked_meanwhile, lowered, grants, lists, recursive, whole_card)
    for part in parts:
        if sys.argv[3:] and part.__name__ not in sys.argv[3:]:
            continue
        before = len(failures)
        try:
            part(hub, xml)
        except Exception as e:  # (the others still run)
            failures.append(f"{type(e).__name__}: {e}")
        failures[before:] = [f"{part.__name__}: {f}" for f in failures[before:]]
    for f in failures:
        print("FAIL:", f, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
