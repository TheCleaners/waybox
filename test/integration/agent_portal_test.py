#!/usr/bin/env python3
"""Integration test: the Agent portal's interim frontend (doc/agent-tools.md,
"The Agent portal"; "A sandboxed agent through the portal"), on a private
session bus, the hub with a stand-in compositor (agent_harness.py), and
sandboxed apps run in bwrap with a /.flatpak-info of the test's
(portal_app.py), as Flatpak runs them.

1. Its own connection: org.waybox.portal.Agent owned by a connection that
   isn't AgentHub1's; the hub's state isn't reachable through it.
2. Identity from the bus: a host program (this test) is refused; one
   whose /.flatpak-info is a folder or a link, refused; a sandboxed one
   known by its /.flatpak-info's app id.
3. One role: no socket before Start; an unknown role refused; "provider"
   without a manifest refused, unasked (with one: agent_portal_provider_test);
   Start refused by the user: Response 1, the
   session unusable (started again: refused).
4. Start, remembered: the compositor asked (kind "portal": app id, role,
   remember, the profile); a restore token; started again, as the other
   role: refused; RegisterProvider on it: refused; ConnectAgent: a socket
   speaking MCP, its tools, no handshake; a second one while it's open:
   refused; the hub's state shows the app id, the binding its app id.
5. Bound to the sender: another app, and another connection of the same
   app, can't use the session; another app's restore token refused and
   recorded; allowed but not remembered: no token, no binding; one
   question per app at a time; a Start withdrawn (Request.Close, only by
   its connection): never answered, its session unusable.
6. Sockets end with their session: closed by its app, the socket closes.
7. The restore token: redeemed without a question, a new one given; the
   old one no longer good (asked again).
8. The app's bus connection goes: its socket closes.
9. After the hub restarts, the token still good; then revoked in the
   settings (Revoke): its socket closes, its session Closed; a question
   up for it, answered yes after: not started; its token no longer good.
10. The audit records it.

Skips (exit 77) without dbus-daemon, bwrap (or user namespaces), or the
Python GObject bindings.

Usage: agent_portal_test.py <hub> <compositor interface XML>
"""
import json
import os
import shutil
import signal
import subprocess
import sys
import tempfile
import time

import wbtest  # noqa: F401 (a home folder of its own)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
    import gi
    gi.require_version("Gio", "2.0")
    from gi.repository import Gio, GLib  # noqa: E402
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)

HUB_NAME, HUB_PATH, HUB_IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"
NAME, PATH, IFACE = "org.waybox.portal.Agent", "/org/freedesktop/portal/desktop", "org.freedesktop.portal.Agent"
HERE = os.path.dirname(os.path.abspath(__file__))
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


class Fatal(Exception):
    """Nothing more can be checked."""


class Sandboxed:
    """portal_app.py in a sandbox of its own, as app `app_id`."""

    def __init__(self, work, address, app_id, name, info_kind="file"):
        info = os.path.join(work, f"{name}.flatpak-info")
        with open(info, "w") as f:
            f.write(f"[Application]\nname={app_id}\nruntime=runtime/org.test.Platform/x86_64/1\n"
                    f"[Instance]\ninstance-id={name}\n")
        # (info_kind "dir" or "symlink": a /.flatpak-info that isn't a file)
        mount = {"file": ["--ro-bind", info, "/.flatpak-info"], "dir": ["--dir", "/.flatpak-info"],
                 "symlink": ["--symlink", info, "/.flatpak-info"]}[info_kind]
        args = ["bwrap", "--die-with-parent", "--unshare-pid", "--ro-bind", "/usr", "/usr",
                "--ro-bind", "/etc", "/etc", "--proc", "/proc", "--dev", "/dev",
                "--bind", work, work, "--ro-bind", HERE, HERE] + mount + ["--chdir", "/"]
        for d in ("/bin", "/lib", "/lib64", "/lib32", "/sbin"):
            if os.path.islink(d):
                args += ["--symlink", os.readlink(d), d]
            elif os.path.isdir(d):
                args += ["--ro-bind", d, d]
        args += ["--", sys.executable, "-I", os.path.join(HERE, "portal_app.py"), address]
        self.log = open(os.path.join(work, f"{name}.log"), "w")
        self.p = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=self.log,
                                  text=True, env={"PATH": "/usr/bin:/bin", "LC_ALL": "C"})
        line = self.p.stdout.readline()
        self.ready = bool(line) and json.loads(line).get("ready", False)

    def do(self, **cmd):
        self.p.stdin.write(json.dumps(cmd) + "\n")
        self.p.stdin.flush()
        line = self.p.stdout.readline()
        return json.loads(line) if line else {"error": "the app ended"}

    def stop(self):
        if self.p.poll() is None:
            self.p.stdin.close()
            try:
                self.p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.p.kill()
                self.p.wait()
        self.log.close()


def sandbox_works(work):
    if shutil.which("bwrap") is None:
        return False
    r = subprocess.run(["bwrap", "--ro-bind", "/", "/", "--tmpfs", "/tmp", "true"], capture_output=True,
                       timeout=10)
    return r.returncode == 0


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentportal-", dir="/tmp")
    if not sandbox_works(work):
        shutil.rmtree(work, ignore_errors=True)
        print("SKIP: no bwrap, or no user namespaces for it", file=sys.stderr)
        return 77
    address = f"unix:path={work}/bus"
    bus = subprocess.run(["dbus-daemon", "--session", "--fork", f"--address={address}", "--print-pid=1"],
                         capture_output=True, text=True, timeout=10)
    if bus.returncode != 0 or not bus.stdout.strip():
        shutil.rmtree(work, ignore_errors=True)
        print("SKIP: dbus-daemon didn't start", file=sys.stderr)
        return 77
    bus_pid = int(bus.stdout.split()[0])
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Tunables]\nInputPause=300 ms\nProposeRate=30\n")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    failures = []
    apps = []
    conn = Gio.DBusConnection.new_for_address_sync(
        address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
        Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.03)
        return pred()

    def dbus(name, method, args, iface="org.freedesktop.DBus", path="/org/freedesktop/DBus"):
        try:
            return conn.call_sync(name, path, iface, method, args, None, Gio.DBusCallFlags.NONE, 3000,
                                  None).unpack()
        except GLib.Error as e:
            return e.message

    def prop(name):
        return dbus(HUB_NAME, "Get", GLib.Variant("(ss)", (HUB_IFACE, name)), "org.freedesktop.DBus.Properties",
                    HUB_PATH)[0]

    def portal_confirms():
        return [c for c in h.confirms if c.get("kind") == "portal"]

    def app(app_id, name, info_kind="file"):
        a = Sandboxed(work, address, app_id, name, info_kind)
        apps.append(a)
        if not a.ready:
            failures.append(f"the sandboxed app {name} didn't start: {open(a.log.name).read()[-800:]}")
        return a

    def mcp_tools(a, slot, rid):
        r = a.do(op="mcp", slot=slot, msg={"jsonrpc": "2.0", "id": rid, "method": "tools/list",
                                           "params": {"_meta": META}})
        return [t.get("name") for t in r.get("reply", {}).get("result", {}).get("tools", [])]

    try:
        if not wait(lambda: "portal: published as org.waybox.portal.Agent" in h.hub_log(), 10) or \
                not wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10):
            failures.append("the portal or the hub's state wasn't published")
            raise Fatal()
        wait(lambda: "org.test.Harness: 4 tools" in h.hub_log(), 10)
        # 1
        portal_owner = dbus("org.freedesktop.DBus", "GetNameOwner", GLib.Variant("(s)", (NAME,)))[0]
        hub_owner = dbus("org.freedesktop.DBus", "GetNameOwner", GLib.Variant("(s)", (HUB_NAME,)))[0]
        if portal_owner == hub_owner:
            failures.append("the portal shares the hub's state's connection")
        r = dbus(portal_owner, "Get", GLib.Variant("(ss)", (HUB_IFACE, "Agents")), "org.freedesktop.DBus.Properties",
                 HUB_PATH)
        if not isinstance(r, str):
            failures.append(f"the hub's state is reachable through the portal's connection: {r}")
        if dbus(NAME, "Get", GLib.Variant("(ss)", (IFACE, "version")), "org.freedesktop.DBus.Properties",
                PATH) != (1,):
            failures.append("the portal's version")
        # 2
        r = dbus(NAME, "CreateSession", GLib.Variant("(a{sv})", ({},)), IFACE, PATH)
        if not isinstance(r, str) or "not sandboxed" not in r:
            failures.append(f"a host program wasn't refused: {r}")
        for kind, why in (("dir", "isn't a file"), ("symlink", "can't be opened")):
            odd = app("org.example.Agent", f"odd-{kind}", kind)
            r = odd.do(op="create")
            if why not in r.get("error", ""):
                failures.append(f"a /.flatpak-info that's a {kind}: {r}")
        a = app("org.example.Agent", "a")
        if not a.ready:
            raise Fatal()
        s = a.do(op="create").get("session", "")
        if not s.startswith("/org/freedesktop/portal/desktop/session/"):
            failures.append(f"CreateSession: {s}")
        if "portal: org.example.Agent (Flatpak) made session" not in h.hub_log():
            failures.append("the app's id wasn't known from its /.flatpak-info")
        # 3
        if "not started" not in a.do(op="connect", session=s).get("error", ""):
            failures.append("a socket before Start")
        if "role" not in a.do(op="start", session=s, role="boss").get("error", ""):
            failures.append("an unknown role wasn't refused")
        if "started already" in a.do(op="start", session=s, role="boss").get("error", "-"):
            failures.append("an unknown role fixed the session's role")
        h.confirm_answers = [False]
        r = a.do(op="start", session=s, role="agent")
        if r.get("response") != 1 or len(portal_confirms()) != 1:
            failures.append(f"Start, the user said no: {r}, {portal_confirms()}")
        if "started already" not in a.do(op="start", session=s, role="agent").get("error", ""):
            failures.append("a refused session started again")
        if "not started" not in a.do(op="connect", session=s).get("error", ""):
            failures.append("a socket on a refused session")
        p = a.do(op="create").get("session", "")
        if "no manifest" not in a.do(op="start", session=p, role="provider").get("error", "") or \
                len(portal_confirms()) != 1:
            failures.append("role provider without a manifest wasn't refused")
        a.do(op="close", session=p)
        a.do(op="close", session=s)
        # 4
        s = a.do(op="create").get("session", "")
        h.confirm_answers = [True]
        r = a.do(op="start", session=s, role="agent", persist=True)
        token = r.get("results", {}).get("restore_token", "")
        if r.get("response") != 0 or r.get("results", {}).get("profile") != "safe" or len(token) < 40:
            failures.append(f"Start, remembered: {r}")
        c = portal_confirms()[-1] if portal_confirms() else {}
        if c.get("app_id") != "org.example.Agent" or c.get("role") != "agent" or c.get("remember") is not True \
                or "Profile: safe" not in c.get("lines", []) or not c.get("by_program") or c.get("can_mute"):
            failures.append(f"the portal's confirmation: {c}")
        if "role is fixed: agent" not in a.do(op="start", session=s, role="provider").get("error", ""):
            failures.append("a started session started again as the other role")
        if "role is agent" not in a.do(op="connect", session=s, method="RegisterProvider").get("error", ""):
            failures.append("the other role's socket wasn't refused")
        slot = a.do(op="connect", session=s).get("slot")
        if slot is None or "harness__echo" not in mcp_tools(a, slot, "l1"):
            failures.append(f"the agent's socket doesn't speak MCP with the hub's tools (slot {slot})")
        else:
            r = a.do(op="mcp", slot=slot, msg={"jsonrpc": "2.0", "id": "c1", "method": "tools/call",
                                               "params": {"name": "harness__echo", "arguments": {"text": "hi"},
                                                          "_meta": META}})
            if "hi" not in json.dumps(r.get("reply", {}).get("result", {}).get("content")):
                failures.append(f"a call through the portal's socket: {r}")
        if "open already" not in a.do(op="connect", session=s).get("error", ""):
            failures.append("a second socket while one's open")
        agents = [x for x in prop("Agents") if x.get("app_id") == "org.example.Agent"]
        bindings = [b for b in prop("Bindings") if b.get("app_id") == "org.example.Agent"]
        if len(agents) != 1 or agents[0].get("profile") != "safe" or len(bindings) != 1 or \
                bindings[0].get("token_file"):
            failures.append(f"the hub's state: {agents}, {bindings}")
        # 5
        b = app("org.example.Other", "b")
        a2 = app("org.example.Agent", "a2")
        for who, other in (("another app", b), ("another connection of the app", a2)):
            if "another connection's session" not in other.do(op="connect", session=s).get("error", ""):
                failures.append(f"{who} took the session's socket")
            if "another connection's session" not in other.do(op="start", session=s, role="agent").get("error", ""):
                failures.append(f"{who} started the session")
            if "another connection's session" not in other.do(op="close", session=s).get("error", ""):
                failures.append(f"{who} closed the session")
        n = len(portal_confirms())
        bs = b.do(op="create").get("session", "")
        r = b.do(op="start", session=bs, role="agent", restore_token=token)
        if r.get("response") != 2 or len(portal_confirms()) != n:
            failures.append(f"another app's restore token: {r}")
        if "presented another app's restore token" not in h.hub_log():
            failures.append("another app's restore token wasn't logged")
        # (allowed, not remembered: no token, no binding)
        h.confirm_answers = [True]
        bs = b.do(op="create").get("session", "")
        r = b.do(op="start", session=bs, role="agent", persist=False)
        if r.get("response") != 0 or "restore_token" in r.get("results", {}) or \
                any(x.get("app_id") == "org.example.Other" for x in prop("Bindings")):
            failures.append(f"allowed, not remembered: {r}, {prop('Bindings')}")
        # (one question per app at a time; a request only its own app's
        # connection may withdraw; withdrawn: no Response, ever)
        h.confirm_answers = []
        x = b.do(op="create").get("session", "")
        rx = b.do(op="start", session=x, role="agent", wait=False).get("request", "")
        if not wait(lambda: len(portal_confirms()) == n + 2):
            failures.append("the question wasn't asked")
        y = b.do(op="create").get("session", "")
        if b.do(op="start", session=y, role="agent").get("response") != 2 or len(portal_confirms()) != n + 2:
            failures.append("a second question for the app while one's up")
        if "another connection's request" not in a.do(op="close_request", request=rx).get("error", ""):
            failures.append("another app withdrew the request")
        if b.do(op="close_request", request=rx).get("error"):
            failures.append("the app couldn't withdraw its request")
        h.confirm_answer(portal_confirms()[-1]["id"], True)
        if not b.do(op="await", request=rx, timeout=1).get("pending"):
            failures.append("a withdrawn request was answered")
        if portal_confirms()[-1]["id"] not in h.closed:
            failures.append("a withdrawn Start's card wasn't closed")
        if "not started" not in b.do(op="connect", session=x).get("error", ""):
            failures.append("a withdrawn Start's session was usable")
        for z in (bs, x, y):
            b.do(op="close", session=z)
        # (a session closed under its card: the card closed too)
        w = b.do(op="create").get("session", "")
        b.do(op="start", session=w, role="agent", wait=False)
        if not wait(lambda: len(portal_confirms()) == n + 3):
            failures.append("a Start after a withdrawn one wasn't asked")
        b.do(op="close", session=w)
        if not wait(lambda: portal_confirms()[-1]["id"] in h.closed):
            failures.append("a closed session's card wasn't closed")
        # (assistants stopped under a card: its request answered, and the app
        # may ask again)
        w = b.do(op="create").get("session", "")
        rw = b.do(op="start", session=w, role="agent", wait=False).get("request", "")
        if not wait(lambda: len(portal_confirms()) == n + 4):
            failures.append("the Start to be stopped wasn't asked")
        h.set_stopped(True)
        r = b.do(op="await", request=rw, timeout=5)
        if r.get("response") != 2:
            failures.append(f"a Start when assistants were stopped: {r}")
        h.set_stopped(False)
        wait(lambda: "changed AssistantsStopped=false" in h.hub_log())
        h.confirm_answers = [True]
        v = b.do(op="create").get("session", "")
        r = b.do(op="start", session=v, role="agent")
        if r.get("response") != 0 or len(portal_confirms()) != n + 5:
            failures.append(f"a Start after the stop: {r}")
        for z in (w, v):
            b.do(op="close", session=z)
        # 6
        a.do(op="close", session=s)
        if not a.do(op="eof", slot=slot).get("eof"):
            failures.append("the socket outlived its session")
        # 7
        n = len(portal_confirms())
        s = a.do(op="create").get("session", "")
        r = a.do(op="start", session=s, role="agent", restore_token=token)
        token2 = r.get("results", {}).get("restore_token", "")
        if r.get("response") != 0 or len(portal_confirms()) != n or not token2 or token2 == token:
            failures.append(f"the restore token: {r}")
        h.confirm_answers = [False]
        s_old = a.do(op="create").get("session", "")
        r = a.do(op="start", session=s_old, role="agent", restore_token=token)
        if r.get("response") != 1 or len(portal_confirms()) != n + 1:
            failures.append(f"a used restore token: {r}")
        a.do(op="close", session=s_old)
        # 8
        slot = a.do(op="connect", session=s).get("slot")
        a.do(op="drop_bus")
        if slot is None or not a.do(op="eof", slot=slot).get("eof"):
            failures.append("the socket outlived its app's bus connection")
        if not wait(lambda: "its connection to the bus closed" in h.hub_log()):
            failures.append("the session didn't end with its app's connection")
        # 9 (after a restart of the hub: remembered answers are its state)
        h.restart()
        if not wait(lambda: h.hub_log().count("portal: published as org.waybox.portal.Agent") >= 2, 10):
            failures.append("the portal wasn't published again after a restart")
        a3 = app("org.example.Agent", "a3")
        s = a3.do(op="create").get("session", "")
        r = a3.do(op="start", session=s, role="agent", restore_token=token2)
        token3 = r.get("results", {}).get("restore_token", "")
        slot = a3.do(op="connect", session=s).get("slot")
        if r.get("response") != 0 or slot is None:
            failures.append(f"redeemed again: {r}")
        # (a question up for the remembered answer, revoked meanwhile: a
        # yes starts nothing)
        h.confirm_answers = []
        n = len(portal_confirms())
        sq = a3.do(op="create").get("session", "")
        rq = a3.do(op="start", session=sq, role="agent", wait=False).get("request", "")
        if not wait(lambda: len(portal_confirms()) == n + 1):
            failures.append("the remembered answer's question wasn't asked")
        binding = bindings[0]["id"] if bindings else ""
        dbus(HUB_NAME, "Revoke", GLib.Variant("(s)", (binding,)), HUB_IFACE, HUB_PATH)
        if portal_confirms():
            h.confirm_answer(portal_confirms()[-1]["id"], True)
        if a3.do(op="await", request=rq).get("response") != 2:
            failures.append("a yes for a revoked answer started the session")
        if slot is not None and not a3.do(op="eof", slot=slot).get("eof"):
            failures.append("the socket outlived its revoked answer")
        if not a3.do(op="closed", session=s).get("closed"):
            failures.append("the session wasn't Closed with its revoked answer")
        h.confirm_answers = [False]
        s = a3.do(op="create").get("session", "")
        r = a3.do(op="start", session=s, role="agent", restore_token=token3)
        if r.get("response") != 1:
            failures.append(f"a revoked answer's token: {r}")
        # 10
        time.sleep(0.2)
        lines = [l for l in h.audit() if l.get("event") == "portal"]
        what = {(l.get("what"), l.get("answer")) for l in lines}
        for want in (("session", None), ("start", "no"), ("start", "yes"), ("start", "remembered"),
                     ("socket", None), ("session-ended", None), ("refused", None)):
            if want not in what:
                failures.append(f"the audit lacks {want}: {sorted(map(str, what))}")
        whys = " ".join(l.get("why", "") for l in lines)
        for want in ("not sandboxed", "another connection's session", "another app's restore token"):
            if want not in whys:
                failures.append(f"the audit lacks the refusal {want!r}")
        if any(token in json.dumps(l) for l in h.audit()):
            failures.append("a restore token in the audit")
    except Fatal:
        pass
    finally:
        for x in apps:
            x.stop()
        h.stop()
        if bus_pid > 1:
            try:
                os.kill(bus_pid, signal.SIGTERM)
            except OSError:
                pass
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-4000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
