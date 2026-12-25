#!/usr/bin/env python3
"""Integration test: the shim picks up an agent's session when the hub
restarts (doc/agent-tools.md, "The hub's lifetime"), with a stand-in
compositor (agent_harness.py) that kills the hub and starts a new one, as
the compositor's supervision does.

For an agent of each era, through waybox-mcp:
1. a call running when the hub goes ends as outcome unknown ("may or may
   not have taken effect"), never "try again"; the shim doesn't exit;
2. the session goes on with the new hub: the older era's initialize
   replayed (its answer not passed on), the stateless era's listen stream
   replayed (its new acknowledgement not passed on);
3. the agent is told its tools may have changed (on its listen stream,
   with its id, in the stateless era);
4. calls work again, on the new hub;
5. an initialize the hub went away before answering is answered by the
   new one, once, and to the agent.

Usage: agent_reconnect_test.py <hub> <shim> <compositor interface XML>
"""
import json
import os
import queue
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
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)

META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


class ShimAgent:
    def __init__(self, shim, env):
        self.p = subprocess.Popen([shim, "--label", "reconnecting"], env=env, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.q = queue.Queue()
        self.seen = []
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        for line in self.p.stdout:
            self.q.put(json.loads(line))

    def send(self, obj):
        self.p.stdin.write(json.dumps(obj) + "\n")
        self.p.stdin.flush()

    def until(self, pred, timeout=10):
        """The first message matching `pred` (others kept in seen)."""
        end = time.time() + timeout
        while time.time() < end:
            try:
                m = self.q.get(timeout=max(0.01, end - time.time()))
            except queue.Empty:
                break
            self.seen.append(m)
            if pred(m):
                return m
        return None


def wait_tools(h, n, timeout=10):
    end = time.time() + timeout
    while time.time() < end:
        if h.hub_log().count("org.test.Harness: 4 tools") >= n:
            return True
        time.sleep(0.05)
    return False


def main():
    hub, shim, xml = sys.argv[1:4]
    work = tempfile.mkdtemp(prefix="waybox-agentreconnect-", dir="/tmp")
    h = Harness(hub, work, xml)
    failures = []
    agents = []
    try:
        if not wait_tools(h, 1):
            failures.append("the hub didn't take the harness's tools")
            return 1
        older = ShimAgent(shim, h.env)
        newer = ShimAgent(shim, h.env)
        agents += [older, newer]
        older.send({"jsonrpc": "2.0", "id": 1, "method": "initialize",
                    "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                               "clientInfo": {"name": "older", "version": "1"}}})
        if not older.until(lambda m: m.get("id") == 1 and "result" in m):
            failures.append("older: initialize")
        older.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        newer.send({"jsonrpc": "2.0", "id": "listen-1", "method": "subscriptions/listen",
                    "params": {"_meta": META, "notifications": {"toolsListChanged": True}}})
        if not newer.until(lambda m: m.get("method") == "notifications/subscriptions/acknowledged"):
            failures.append("newer: the listen's acknowledgement")
        # 1
        older.send({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                    "params": {"name": "harness__sleep", "arguments": {"ms": 3000}}})
        newer.send({"jsonrpc": "2.0", "id": 2, "method": "tools/call",
                    "params": {"name": "harness__sleep", "arguments": {"ms": 3000}, "_meta": META}})
        time.sleep(0.3)
        seen_before = {id(a): len(a.seen) for a in (older, newer)}
        h.restart()
        for name, a in (("older", older), ("newer", newer)):
            r = a.until(lambda m: m.get("id") == 2)
            text = (r or {}).get("result", {}).get("content", [{}])[0].get("text", "")
            if not r or r["result"].get("isError") is not True or "may or may not" not in text:
                failures.append(f"{name}: the call cut short: {r}")
            if a.p.poll() is not None:
                failures.append(f"{name}: the shim exited when the hub went")
        if not wait_tools(h, 2):
            failures.append("the new hub didn't take the harness's tools")
        # 3 (and 2: nothing of the replays reaches the agents)
        r = older.until(lambda m: m.get("method") == "notifications/tools/list_changed")
        if not r:
            failures.append("older: not told its tools may have changed")
        r = newer.until(lambda m: m.get("method") == "notifications/tools/list_changed")
        if not r or r.get("params", {}).get("_meta", {}).get(
                "io.modelcontextprotocol/subscriptionId") != "listen-1":
            failures.append(f"newer: not told on its listen stream: {r}")
        # 4
        older.send({"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                    "params": {"name": "harness__echo", "arguments": {"text": "again"}}})
        newer.send({"jsonrpc": "2.0", "id": 3, "method": "tools/call",
                    "params": {"name": "harness__echo", "arguments": {"text": "again"}, "_meta": META}})
        for name, a in (("older", older), ("newer", newer)):
            r = a.until(lambda m: m.get("id") == 3)
            if not r or "result" not in r or r["result"].get("isError"):
                failures.append(f"{name}: a call after the restart: {r}")
        # 2: no replayed initialize's answer, no second acknowledgement
        if any(m.get("id") == "waybox-mcp:replayed-initialize" for m in older.seen):
            failures.append("older: the replayed initialize's answer reached the agent")
        acks = [m for m in newer.seen[seen_before[id(newer)]:]
                if m.get("method") == "notifications/subscriptions/acknowledged"]
        if acks:
            failures.append(f"newer: a second acknowledgement reached the agent: {acks}")
        # 5 (the hub held, so that it can't answer first)
        early = ShimAgent(shim, h.env)
        agents.append(early)
        if "connected to" not in early.p.stderr.readline():
            failures.append("early: not connected")
        h.hub.send_signal(signal.SIGSTOP)
        early.send({"jsonrpc": "2.0", "id": "first", "method": "initialize",
                    "params": {"protocolVersion": "2025-11-25", "capabilities": {},
                               "clientInfo": {"name": "early", "version": "1"}}})
        time.sleep(0.5)
        h.restart()
        r = early.until(lambda m: m.get("id") == "first", 15)
        if not r or "serverInfo" not in r.get("result", {}):
            failures.append(f"early: its initialize after the restart: {r}")
        early.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        early.send({"jsonrpc": "2.0", "id": 2, "method": "ping"})
        if not early.until(lambda m: m.get("id") == 2):
            failures.append("early: nothing answered after its initialize")
        if len(early.seen) != 2:
            failures.append(f"early: more than its answers: {early.seen}")
    finally:
        for a in agents:
            if a.p.poll() is None:
                a.p.kill()
        h.stop()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-2000:], file=sys.stderr)
        shutil.rmtree(work, ignore_errors=True)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
