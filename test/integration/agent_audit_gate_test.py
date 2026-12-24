#!/usr/bin/env python3
"""Integration test: a high-impact call runs only once its intent is in
the audit (doc/agent-tools.md, "The audit log"), with a stand-in
compositor (agent_harness.py). The distribution's settings set
Preset=full, so nothing asks.

1. the audit can't be written (its state folder is a file): an exec call
   (harness__run) is refused, saying why, and never reaches the provider;
   the hub says so in its log;
2. a read call (harness__echo), not high-impact, still runs.

Usage: agent_audit_gate_test.py <hub> <compositor interface XML>
"""
import os
import shutil
import sys
import tempfile
import time

import wbtest  # noqa: F401 (a home folder of its own)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)


def main():
    hub, xml = sys.argv[1:3]
    work = tempfile.mkdtemp(prefix="waybox-agentgate-", dir="/tmp")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n")
    # (no folder can be made under a file, whoever runs this)
    with open(os.path.join(work, "state"), "w") as f:
        f.write("not a folder\n")
    h = Harness(hub, work, xml)
    failures = []

    def text(r):
        return "".join(c.get("text", "") for c in (r or {}).get("result", {}).get("content", []))

    try:
        end = time.time() + 10
        while "org.test.Harness: 4 tools" not in h.hub_log() and time.time() < end:
            time.sleep(0.05)
        a = h.agent()
        # 1
        a.call(1, "harness__run", {"command": "true"})
        r = a.answer(1)
        if (r or {}).get("result", {}).get("isError") is not True or "audit" not in text(r) or \
                any(name == "run" for name, _ in h.calls):
            failures.append(f"an exec call with no audit: {r}, the provider got {h.calls}")
        if "couldn't record a call's intent" not in h.hub_log():
            failures.append("the hub didn't say why")
        # 2
        a.call(2, "harness__echo", {"text": "hi"})
        r = a.answer(2)
        if (r or {}).get("result", {}).get("isError") or not any(name == "echo" for name, _ in h.calls):
            failures.append(f"a read call with no audit: {r}")
        a.close()
    finally:
        h.stop()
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
