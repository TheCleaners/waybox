#!/usr/bin/env python3
"""Integration test: agents bound to profiles (doc/agent-tools.md, "Agent
profiles"; "Binding an agent to a profile"), on a private session bus,
with a stand-in compositor (agent_harness.py). The distribution's
settings set Preset=trusted: the default for agents without a binding.

1. Propose a binding (profile "full", a label): the compositor asked
   (Confirm, kind "binding": the profile and label shown); refused: no
   binding; an unknown profile: refused at once;
2. confirmed: a token minted, in a file of its own (mode 0600, in a
   folder only the user's); Bindings lists it (its file, never the token);
   the hub's state has only its hash; the agent integration it's for
   ("integration": shown on the confirmation by its description's name,
   kept, listed); a second binding of that label, or an integration that
   isn't an app id: refused at once;
3. an agent with the token: profile "full" (zap runs unasked); one
   without, or with a wrong token: the default ("trusted": zap asks);
4. a connected agent bound ("connection"): its program shown;
5. Revoke(the binding's id): gone, its token file too, the bound agent
   closed; its token now gives the default;
6. the audit: binding created, refused; revoke.

Usage: agent_bind_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading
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

NAME, PATH, IFACE = "org.waybox.AgentHub1", "/org/waybox/AgentHub1", "org.waybox.AgentHub1"


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentbind-", dir="/tmp")
    bus = subprocess.run(["dbus-daemon", "--session", "--fork", "--print-address=1", "--print-pid=1"],
                         capture_output=True, text=True, timeout=10)
    lines = bus.stdout.split()
    if bus.returncode != 0 or len(lines) < 2:
        print("SKIP: dbus-daemon didn't start", file=sys.stderr)
        return 77
    address, bus_pid = lines[0], int(lines[1])
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n[Tunables]\nInputPause=300 ms\nQuestionRate=30\nProposeRate=30\n")
    # (an agent integration file, for the name its binding's card shows)
    clients = os.path.join(work, "data", "agents", "clients")
    os.makedirs(clients)
    with open(os.path.join(clients, "org.example.Assistant.ini"), "w") as f:
        f.write("[Agent]\nVersion=1\nName=Example Assistant\nAsk=example %q\n")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    failures = []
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

    def text(r):
        return "".join(c.get("text", "") for c in (r or {}).get("result", {}).get("content", []))

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        wait(lambda: "org.test.Harness: 4 tools" in h.hub_log(), 10)
        # 1
        h.confirm_answers = [False]
        if propose(kind="binding", profile="full", label="laptop") != "ok":
            failures.append("Propose binding refused")
        if not wait(lambda: any(c.get("kind") == "binding" for c in h.confirms)):
            failures.append("the binding wasn't sent to be confirmed")
        else:
            c = [c for c in h.confirms if c.get("kind") == "binding"][-1]
            if "Profile: full" not in c.get("lines", []) or "Label: laptop" not in c.get("lines", []):
                failures.append(f"the binding's confirmation: {c}")
        time.sleep(0.4)
        if prop("Bindings"):
            failures.append("a refused binding was made")
        if "safe, trusted or full" not in propose(kind="binding", profile="godmode", label="x"):
            failures.append("an unknown profile wasn't refused")
        # 2
        h.confirm_answers = [True]
        propose(kind="binding", profile="full", label="laptop", integration="org.example.Assistant")
        if not wait(lambda: len(prop("Bindings")) == 1):
            failures.append("the binding wasn't made")
            return 1
        b = prop("Bindings")[0]
        c = [c for c in h.confirms if c.get("kind") == "binding"][-1]
        if "For: Example Assistant (org.example.Assistant)" not in c.get("lines", []):
            failures.append(f"the binding's agent not shown: {c}")
        if b.get("integration") != "org.example.Assistant":
            failures.append(f"the binding's integration: {b}")
        if "exists" not in propose(kind="binding", profile="safe", label="laptop"):
            failures.append("a second binding of a label wasn't refused")
        if "not an app id" not in propose(kind="binding", profile="safe", label="other",
                                          integration="../not an id"):
            failures.append("an integration that isn't an app id wasn't refused")
        path = b.get("token_file", "")
        st = os.stat(path) if os.path.exists(path) else None
        if st is None or stat.S_IMODE(st.st_mode) != 0o600 or \
                stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode) != 0o700 or \
                b.get("profile") != "full" or not b.get("id", "").startswith("b-"):
            failures.append(f"the binding: {b}, {st}")
        token = open(path).read().strip()
        with open(os.path.join(work, "state", "agents", "tools", "bindings.ini")) as f:
            state = f.read()
        if "Integration=org.example.Assistant" not in state:
            failures.append(f"the binding's integration not kept: {state}")
        if token in state or token in str(prop("Bindings")) or len(token) < 40:
            failures.append("the token is somewhere other than its file (or too short)")
        # 3
        bound = h.agent(token)
        if bound.handshake.get("profile") != "full":
            failures.append(f"the bound agent's profile: {bound.handshake}")
        n = len(h.questions)
        bound.call(1, "harness__zap", {"window": "w-1"})
        r1 = bound.answer(1)
        if len(h.questions) != n or (r1 or {}).get("result", {}).get("isError"):
            failures.append(f"full: zap asked or refused: {r1}")
        for t in (None, "not-a-token-anyone-has"):
            other = h.agent(t)
            if other.handshake.get("profile") != "trusted":
                failures.append(f"without a binding ({t}): {other.handshake}")
            h.answers = ["deny"]
            m = len(h.questions)
            other.call(2, "harness__zap", {"window": "w-2"})
            other.answer(2)
            if len(h.questions) != m + 1:
                failures.append(f"without a binding ({t}): zap not asked")
            other.close()
        # 4
        h.confirm_answers = [None]
        # (those closed above are listed until the hub sees them go)
        wait(lambda: len(prop("Agents")) == 1)
        agents = prop("Agents")
        if agents:
            propose(kind="binding", profile="trusted", label="that one", connection=agents[0]["id"])
            if not wait(lambda: any(c.get("kind") == "binding" and any(l.startswith("Program: ")
                                                                       for l in c.get("lines", []))
                                    for c in h.confirms)):
                failures.append(f"binding a connected agent: its program not shown: {h.confirms[-1:]}")
        # 5: revoked while its state can't be written (its folder made
        # read-only): revoked at once, said not saved; written once it can
        # be, so a restart doesn't bring it back
        tools_state = os.path.join(h.state_dir, "agents", "tools")
        state_file = os.path.join(tools_state, "bindings.ini")
        os.chmod(tools_state, 0o500)
        try:
            r = call("Revoke", GLib.Variant("(s)", (b["id"],)))
            if "not saved" not in r:
                failures.append(f"Revoke, its state unwritable: {r}")
            if not wait(lambda: not prop("Bindings")) or os.path.exists(path):
                failures.append("Revoke didn't remove the binding and its token file")
            if not wait(lambda: "its binding was removed" in h.hub_log()):
                failures.append("the bound agent wasn't closed")
            again = h.agent(token)
            if again.handshake.get("profile") != "trusted":
                failures.append(f"a removed binding's token still worked: {again.handshake}")
            again.close()
            bound.close()
            # (a binding made while it can't be written: none, no token left)
            tokens_dir = os.path.join(h.work, "config", "agents", "tools", "tokens")
            before = sorted(os.listdir(tokens_dir)) if os.path.isdir(tokens_dir) else []
            h.confirm_answers = [True]
            propose(kind="binding", profile="safe", label="unsaved")
            if not wait(lambda: "a binding couldn't be made" in h.hub_log()) or prop("Bindings"):
                failures.append(f"a binding made unsaved: {prop('Bindings')}")
            after = sorted(os.listdir(tokens_dir)) if os.path.isdir(tokens_dir) else []
            if after != before:
                failures.append(f"an unsaved binding's token left: {after}")
        finally:
            os.chmod(tools_state, 0o700)
        if not wait(lambda: b["id"][2:] not in open(state_file).read(), 12):
            failures.append(f"the revocation never written: {open(state_file).read()}")
        published = h.hub_log().count("published as org.waybox.AgentHub1")
        h.restart()
        wait(lambda: h.hub_log().count("published as org.waybox.AgentHub1") > published, 10)
        again = h.agent(token)
        if again.handshake.get("profile") != "trusted":
            failures.append(f"after a restart, a revoked token worked again: {again.handshake}")
        again.close()
        # 6
        time.sleep(0.2)
        what = {(l.get("event"), l.get("what")) for l in h.audit()}
        if ("binding", "created") not in what or ("binding", "refused") not in what or \
                not any(l.get("event") == "revoke" and l.get("binding") for l in h.audit()):
            failures.append(f"the audit: {sorted(x for x in what if x[0] in ('binding', 'revoke'))}")
    finally:
        h.stop()
        if bus_pid > 1:
            try:
                os.kill(bus_pid, signal.SIGTERM)
            except OSError:
                pass
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-2500:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
