#!/usr/bin/env python3
"""Integration test: calls under way when something ends them
(doc/agent-tools.md, "Calls"), one of each kind the hub runs or passes on:
a notice with buttons, a prompt, a file chooser, a capture, and a tool of a
provider's. The compositor (agent_harness.py), the notification daemon, the
portal and Waybox's window are stand-ins that answer none of them. The
hub's own four answer a cancel at once, the provider's only later.

1. The stop key: every one ends as outcome unknown, the agent told.
2. The agent cancels each; 3. the agent goes away: cancellation requested.
4. The compositor goes: the hub ends, cleanly.
5. A new hub. CallTimeout (the capture, the provider's) and CallDeadline
   (those that wait on the user, kept alive): outcome unknown.
Each time: one line a call in the audit, a "late" one only for the
provider's answer that came after outcome unknown (never for the hub's own
cancel), and the same hub still running, its slots free again.

Usage: agent_held_test.py <hub> <compositor interface XML> <AgentUI1 XML> [NAME...]
(NAMEs: only those calls (KINDS) and those ways to end (WAYS))
"""
import json
import os
import shlex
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
KINDS = ("notify", "ask", "pick_file", "sleep", "capture_window")
WAYS = ("stopped", "cancelled", "left", "hub", "time")


def wait(pred, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        if pred():
            return True
        time.sleep(0.02)
    return pred()


class Standin:
    """A stand-in on the session bus, its lines counted by their first word."""

    def __init__(self, script, address):
        self.p = subprocess.Popen([sys.executable, os.path.join(HERE, script)], text=True,
                                  env=dict(os.environ, DBUS_SESSION_BUS_ADDRESS=address),
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE)
        self.lines = []
        threading.Thread(target=lambda: [self.lines.append(l) for l in self.p.stdout], daemon=True).start()

    def count(self, word):
        return sum(l.split()[:1] == [word] for l in list(self.lines))

    def stop(self):
        self.p.stdin.close()
        try:
            self.p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()


def main():
    hub, xml, ui_xml = sys.argv[1:4]
    if shutil.which("dbus-daemon") is None:
        print("SKIP: no dbus-daemon", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-held-", dir="/tmp")
    kinds = [k for k in KINDS if k in sys.argv[4:]] or KINDS
    ways = [w for w in WAYS if w in sys.argv[4:]] or WAYS
    failures = []
    h = bus = notices = portal = None
    try:
        bus, address = wbtest.private_bus(work)
        notices = Standin("notifications_standin.py", address)
        portal = Standin("file_chooser_standin.py", address)
        if not wait(lambda: notices.count("ready") and portal.count("ready")):
            print("SKIP: the stand-ins didn't start", file=sys.stderr)
            return 77
        etc = os.path.join(work, "etc", "agents", "tools")
        os.makedirs(etc)

        def settings(tunables):
            # (MaxInFlight: a slot kept by a call that ended would hold up
            # those after)
            with open(os.path.join(etc, "settings.ini"), "w") as f:
                f.write(f"[Agent Tools]\nPreset=full\n[Tunables]\nMaxInFlight=5\n{tunables}")
        settings("")
        window_log, commands = os.path.join(work, "window.log"), os.path.join(work, "window.commands")
        with open(commands, "w") as f:
            f.write("mode wait\n")
        window = os.path.join(work, "waybox-agent-ui")
        with open(window, "w") as f:
            f.write(f"#!/bin/sh\nexec {shlex.quote(sys.executable)} "
                    f"{shlex.quote(os.path.join(HERE, 'ui_provider_standin.py'))} --stdin "
                    f"{shlex.quote(ui_xml)} >> {shlex.quote(window_log)} 2>&1\n")
        os.chmod(window, 0o755)
        h = Harness(hub, work, xml, agent_ui=True, capture="held",
                    env_extra={"DBUS_SESSION_BUS_ADDRESS": address, "WAYBOX_AGENT_UI": window,
                               "UI_STANDIN_COMMANDS": commands,
                               # (it ends with D-Bus calls out: not for the leak check)
                               "ASAN_OPTIONS": os.environ.get("ASAN_OPTIONS", "") + ":detect_leaks=0"})

        def prompts():
            try:
                with open(window_log) as f:
                    return sum(l.startswith("call Ask ") for l in f)
            except OSError:
                return 0

        def begin(what, sleep_ms):
            """An agent with one of each under way: it, and their ids."""
            agent, ids = h.agent(), {}
            for tool, name, args, seen in (
                    ("notify", "ui__notify", {"title": "Go?", "actions": ["Yes"]}, lambda: notices.count("notify")),
                    ("ask", "ui__ask", {"prompt": "Name?"}, prompts),
                    ("pick_file", "ui__pick_file", {"prompt": "Any"}, lambda: portal.count("open")),
                    ("sleep", "harness__sleep", {"ms": sleep_ms}, lambda: len(h.calls)),
                    ("capture_window", "desktop__capture_window", {"window": "w-1"},
                     lambda: len(h.captures_held))):
                if tool not in kinds:
                    continue
                if not agent.offers(name):
                    failures.append(f"{what}: {name} isn't offered")
                n, ids[tool] = seen(), len(ids) + 1
                agent.call(ids[tool], name, args)
                if not wait(lambda: seen() > n):
                    failures.append(f"{what}: {tool} never got under way: {agent.answer(ids[tool], 0.1)}")
            time.sleep(0.2)  # (their handles back in the hub)
            return agent, ids

        def ended(what, at, outcome, whys, late):
            """What the audit says since line `at`."""
            late = [t for t in late if t in kinds]

            def lines(event):
                return [l for l in h.audit()[at:] if l.get("event") == event]
            wait(lambda: len(lines("call")) >= len(kinds) and len(lines("late")) >= len(late))
            time.sleep(0.3)  # (nothing more comes)
            got = sorted((l["tool"], l["outcome"], l["why"]) for l in lines("call"))
            want = sorted((t, outcome, whys.get(t, whys.get(""))) for t in kinds)
            if got != want:
                failures.append(f"{what}: the audit has {got}")
            if [l["tool"] for l in lines("late")] != late:
                failures.append(f"{what}: late: {[l['tool'] for l in lines('late')]}")
            if h.hub.poll() is not None:
                raise RuntimeError(f"{what}: the hub ended ({h.hub.returncode})")

        def told(what, agent, ids):
            for tool, rid in ids.items():
                if "may or may not have taken effect" not in json.dumps(agent.answer(rid)):
                    failures.append(f"{what}: {tool} answered {agent.answer(rid, 0.1)}")

        # 1
        if "stopped" in ways:
            agent, ids = begin("stopped", 1500)
            at = len(h.audit())
            h.set_stopped(True)
            ended("stopped", at, "outcome-unknown", {"": "stopped"}, ["sleep"])
            told("stopped", agent, ids)
            agent.close()
            h.set_stopped(False)
            wait(lambda: any(l.get("what") == "resumed" for l in h.audit()))
        # 2
        if "cancelled" in ways:
            agent, ids = begin("cancelled", 1000)
            at = len(h.audit())
            for rid in ids.values():
                agent.cancel(rid)
            ended("cancelled", at, "cancellation-requested", {"": "level"}, [])
            agent.close()
        # 3
        if "left" in ways:
            agent, ids = begin("left", 1000)
            at = len(h.audit())
            agent.close()
            ended("left", at, "cancellation-requested", {"": "level"}, [])
        # 4
        if "hub" in ways:
            begin("the hub ending", 1000)
            h.conn.close_sync(None)  # (the compositor gone: how a hub ends)
            try:
                if h.hub.wait(timeout=10) != 0:
                    failures.append(f"the hub ended with {h.hub.returncode}")
            except subprocess.TimeoutExpired:
                failures.append("the hub didn't end")
        # 5
        if "time" in ways:
            settings("CallTimeout=1500 ms\nCallDeadline=4 s\n")
            up = h.hub_log().count("org.test.Harness: 4 tools")
            h.restart()
            wait(lambda: h.hub_log().count("org.test.Harness: 4 tools") > up)
            at = len(h.audit())
            agent, ids = begin("out of time", 2500)
            ended("out of time", at, "outcome-unknown",
                  {"": "CallDeadline", "capture_window": "CallTimeout", "sleep": "CallTimeout"}, ["sleep"])
            told("out of time", agent, ids)
            agent.close()
    except Exception as e:
        failures.append(f"{type(e).__name__}: {e}")
    finally:
        if h is not None:
            h.stop()
            if failures:
                print(h.hub_log()[-6000:], file=sys.stderr)
        for s in (notices, portal):
            if s is not None:
                s.stop()
        if bus is not None:
            bus.terminate()
            bus.wait()
        shutil.rmtree(work, ignore_errors=True)
    for f in failures:
        print("FAIL:", f, file=sys.stderr)
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
