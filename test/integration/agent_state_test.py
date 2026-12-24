#!/usr/bin/env python3
"""Integration test: the hub's state for surfaces (doc/agent-tools.md,
"State for surfaces"; org.waybox.AgentHub1), on a private session bus,
with a stand-in compositor (agent_harness.py). The distribution's
settings set Preset=trusted (destroy at ask).

1. published: Version 1; Providers: the harness's, approved, 4 tools,
   the highest exec;
2. Agents: the connected agent, its label and profile; later, what it
   has had data from (seen: the flow guard's record);
3. Pending: a question waiting (tool, sensitivity), gone once cancelled;
4. Grants: a session grant (its tool, profile, until 0); PropertiesChanged
   says so; Revoke(id) ends it (the next call asks again); RevokeAll ends
   them all;
5. a call running: Active lists it; CallStarted, then CallEnded with its
   outcome and the hub's own message;
6. RecentCalls: the latest, metadata only;
7. Unconfirmed: a raise in the user's file, waiting;
7b. Propose: "level" asks again about raises kept as they were;
   "resume" goes to the compositor (Confirm, kind "resume"); past three
   a minute, refused; a kind not supported yet, refused;
8. Stop: passed on to the compositor (StopAssistants);
9. no arguments anywhere: a call's argument value appears in no property,
   signal or RecentCalls answer.

Usage: agent_state_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import signal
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
SECRET = "w-plum-7731"  # an argument value that must never reach the bus


def main():
    hub, xml = sys.argv[1:3]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-agentstate-", dir="/tmp")
    # (a session bus of the test's own: never the user's)
    bus = subprocess.run(["dbus-daemon", "--session", "--fork", "--print-address=1", "--print-pid=1"],
                         capture_output=True, text=True, timeout=10)
    lines = bus.stdout.split()
    if bus.returncode != 0 or len(lines) < 2:
        print(f"SKIP: dbus-daemon didn't start: {bus.stderr}", file=sys.stderr)
        return 77
    address, bus_pid = lines[0], int(lines[1])
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n[Tunables]\nInputPause=300 ms\nQuestionRate=30\n")
    h = Harness(hub, work, xml, env_extra={"DBUS_SESSION_BUS_ADDRESS": address})
    failures = []
    seen = []  # every signal's body, as text
    lock = threading.Lock()

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.03)
        return pred()

    ctx = GLib.MainContext.new()
    loop = GLib.MainLoop.new(ctx, False)
    conn = [None]

    def run():
        ctx.push_thread_default()
        c = Gio.DBusConnection.new_for_address_sync(
            address, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT |
            Gio.DBusConnectionFlags.MESSAGE_BUS_CONNECTION, None, None)

        def on_signal(_c, _s, _p, iface, name, params):
            with lock:
                seen.append((name, params.unpack()))
        c.signal_subscribe(None, None, None, PATH, None, Gio.DBusSignalFlags.NONE, on_signal)
        conn[0] = c
        loop.run()
    threading.Thread(target=run, daemon=True).start()
    wait(lambda: conn[0] is not None)

    def prop(name):
        r = conn[0].call_sync(NAME, PATH, "org.freedesktop.DBus.Properties", "Get",
                              GLib.Variant("(ss)", (IFACE, name)), None, Gio.DBusCallFlags.NONE,
                              3000, None)
        return r.unpack()[0]

    def call(method, args=None, sig=None):
        r = conn[0].call_sync(NAME, PATH, IFACE, method, args, None, Gio.DBusCallFlags.NONE, 3000, None)
        return r.unpack() if r is not None else None

    def signals(name):
        with lock:
            return [p for n, p in seen if n == name]

    try:
        wait(lambda: "published as org.waybox.AgentHub1" in h.hub_log(), 10)
        wait(lambda: "org.test.Harness: 4 tools" in h.hub_log(), 10)
        # 1
        provs = prop("Providers")
        if prop("Version") != 1 or len(provs) != 1 or provs[0].get("id") != "org.test.Harness" or \
                provs[0].get("state") != "approved" or provs[0].get("tools") != 4 or \
                provs[0].get("highest") != "exec":
            failures.append(f"Providers: {provs}")
        # 2
        a = h.agent()
        if not wait(lambda: len(prop("Agents")) == 1):
            failures.append("Agents: none")
        else:
            ag = prop("Agents")[0]
            # (no binding: the preset in force, here the distribution's)
            if ag.get("label") != "harness-agent" or ag.get("profile") != "trusted" or not ag.get("since"):
                failures.append(f"Agents: {ag}")
        # 3
        h.answers = [None]
        a.call(1, "harness__zap", {"window": SECRET})
        if not wait(lambda: len(prop("Pending")) == 1):
            failures.append("Pending: the question waiting isn't listed")
        else:
            p = prop("Pending")[0]
            if p.get("tool") != "zap" or p.get("sensitivity") != "destroy":
                failures.append(f"Pending: {p}")
        # (the harness has the question, and has taken its answer: Pending is
        # the hub's, listed before the harness's thread gets to its Ask, and
        # the next step's answers mustn't go to this one)
        if not wait(lambda: len(h.questions) == 1):
            failures.append("the harness never got the question")
        a.cancel(1)
        if not wait(lambda: len(prop("Pending")) == 0):
            failures.append("Pending: a cancelled question still listed")
        # 4
        h.answers = ["session"]
        a.call(2, "harness__zap", {"window": SECRET})
        a.answer(2)
        if not wait(lambda: len(prop("Grants")) == 1):
            failures.append("Grants: the session grant isn't listed")
        else:
            gr = prop("Grants")[0]
            if gr.get("tool") != "zap" or gr.get("until") != 0 or not gr.get("id", "").startswith("g-"):
                failures.append(f"Grants: {gr}")
            if not wait(lambda: any(p[0] == IFACE and "Grants" in p[1] for p in signals("PropertiesChanged"))):
                failures.append("no PropertiesChanged for Grants")
            call("Revoke", GLib.Variant("(s)", (gr["id"],)))
            if not wait(lambda: len(prop("Grants")) == 0):
                failures.append("Revoke didn't end the grant")
            n = len(h.questions)
            h.answers = ["deny"]
            a.call(3, "harness__zap", {"window": SECRET})
            a.answer(3)
            if len(h.questions) != n + 1:
                failures.append("a revoked grant still covered a call")
        h.answers = ["session", "session"]
        a.call(4, "harness__zap", {"window": "w-4"})
        a.answer(4)
        a.call(5, "harness__zap", {"window": "w-5"})
        a.answer(5)
        wait(lambda: len(prop("Grants")) == 2)
        call("RevokeAll")
        if not wait(lambda: len(prop("Grants")) == 0):
            failures.append("RevokeAll left grants")
        # (the flow guard's record: what the agent had data from)
        if "destroy" not in prop("Agents")[0].get("seen", []):
            failures.append(f"Agents' seen: {prop('Agents')}")
        # 5
        a.call(6, "harness__sleep", {"ms": 800})
        if not wait(lambda: len(prop("Active")) == 1, 3):
            failures.append("Active: the running call isn't listed")
        a.answer(6)
        if not wait(lambda: any(p[0].get("tool") == "sleep" for p in signals("CallStarted"))):
            failures.append("no CallStarted")
        ended = [p[0] for p in signals("CallEnded") if p[0].get("tool") == "sleep"]
        if not wait(lambda: [p[0] for p in signals("CallEnded") if p[0].get("tool") == "sleep"]):
            failures.append("no CallEnded")
        ended = [p[0] for p in signals("CallEnded") if p[0].get("tool") == "sleep"]
        if ended and (ended[-1].get("outcome") != "completed" or ended[-1].get("message") != "It ran."):
            failures.append(f"CallEnded: {ended[-1]}")
        # 6
        recent = call("RecentCalls", GLib.Variant("(u)", (2,)))[0]
        if len(recent) != 2 or recent[-1].get("tool") != "sleep" or any("args" in r for r in recent):
            failures.append(f"RecentCalls: {recent}")
        # 7
        user = os.path.join(work, "config", "agents", "tools")
        os.makedirs(user, exist_ok=True)
        h.confirm_answers = [None]
        with open(os.path.join(user, "settings.ini"), "w") as f:
            f.write("[Levels]\nexec=allow\n")
        if not wait(lambda: any(u.get("key") == "[Levels] exec" and u.get("file") == "allow"
                                for u in prop("Unconfirmed"))):
            failures.append(f"Unconfirmed: {prop('Unconfirmed')}")
        # 7b
        def propose(kind, token=None):
            change = {"kind": GLib.Variant("s", kind)}
            if token:
                change["activation_token"] = GLib.Variant("s", token)
            try:
                call("Propose", GLib.Variant("(a{sv})", (change,)))
                return "ok"
            except GLib.Error as e:
                return e.message
        wait(lambda: len(h.confirms) >= 1)
        h.confirm_answer(h.confirms[-1]["id"], False)  # Keep As Is: not asked again by itself
        time.sleep(0.4)
        n = len(h.confirms)
        h.confirm_answers = [None]
        if propose("level") != "ok" or not wait(lambda: len(h.confirms) == n + 1):
            failures.append("Propose level didn't ask again")
        if propose("resume") != "ok" or not wait(lambda: h.confirms[-1].get("kind") == "resume"):
            failures.append(f"Propose resume: {h.confirms[-1:]}")
        if propose("level") != "ok":
            failures.append("a third Propose refused")
        if "ProposeRate" not in propose("level"):
            failures.append("a fourth Propose within the minute wasn't refused")
        # (past it, but the user's own act: its activation token made from a
        # physical press, as the compositor says; shown, not counted)
        h.user_tokens = {"act-1": os.getpid()}
        n = len(h.confirms)
        if propose("resume", "act-1") != "ok" or not wait(lambda: len(h.confirms) == n + 1):
            failures.append("past ProposeRate, the user's own click wasn't shown")
        if "ProposeRate" not in propose("level"):
            failures.append("past ProposeRate, a program's own Propose wasn't refused")
        # (the user's own click's card isn't a program's: no "don't ask again")
        if h.confirms[-1].get("by_program"):
            failures.append("the user's own click's card was marked a program's")

        if "can't propose" not in propose("binding") and "ProposeRate" not in propose("binding"):
            failures.append("an unsupported kind wasn't refused")
        if not any(l.get("event") == "propose" and l.get("refused") == "rate" for l in h.audit()):
            failures.append("a refused Propose isn't in the audit")
        # 8
        if prop("Stopped"):
            failures.append("Stopped before any stop")
        call("Stop")
        if not wait(lambda: h.stop_requests == 1):
            failures.append("Stop wasn't passed on to the compositor")
        # (done once the compositor says so: Stopped follows it)
        h.set_stopped(True)
        if not wait(lambda: prop("Stopped")):
            failures.append("Stopped didn't follow the compositor's stop")
        # (its change sent, as a settings page watches it)
        if not wait(lambda: any(p[1].get("Stopped") is True for p in signals("PropertiesChanged"))):
            failures.append("Stopped's change not sent")
        h.set_stopped(False)
        if not wait(lambda: not prop("Stopped")):
            failures.append("Stopped didn't follow the resume")
        if not wait(lambda: any(p[1].get("Stopped") is False for p in signals("PropertiesChanged"))):
            failures.append("Stopped's change on resume not sent")
        # 9
        everything = str([prop(n) for n in ("Agents", "Providers", "Grants", "Active", "Pending",
                                             "Unconfirmed")]) + str(seen) + \
            str(call("RecentCalls", GLib.Variant("(u)", (100,))))
        if SECRET in everything:
            failures.append("an argument's value reached the bus")
        a.close()
    finally:
        h.stop()
        loop.quit()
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
