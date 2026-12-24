#!/usr/bin/env python3
"""Integration test: the stop key in the hub (doc/agent-tools.md, "The
stop key"), with a stand-in compositor (agent_harness.py) that stops and
resumes as the compositor does. The distribution's settings set
Preset=trusted (destroy at ask).

1. before: a session grant for zap on w-1;
2. stopped, with a slow read call running, a zap question up and another
   zap call waiting behind it: the running call ends as outcome unknown
   (the provider asked to stop), the asked and waiting ones refused
   ("stopped by the user"); no CloseQuestion (the compositor closed its
   questions itself);
3. while stopped: a read call (echo) runs; zap and run (exec) refused
   unasked;
4. resumed: the grant is gone, so zap on w-1 asks again;
5. stopped again, and the hub restarted: still stopped (the compositor's
   state); resumed;
6. the audit: stop (stopped, with the calls ended and grants revoked;
   resumed).

Usage: agent_stop_test.py <hub> <compositor interface XML>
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
    work = tempfile.mkdtemp(prefix="waybox-agentstop-", dir="/tmp")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n[Tunables]\nInputPause=300 ms\nQuestionRate=30\n")
    h = Harness(hub, work, xml)
    failures = []

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.02)
        return pred()

    def text(r):
        return "".join(c.get("text", "") for c in (r or {}).get("result", {}).get("content", []))

    try:
        wait(lambda: "org.test.Harness: 4 tools" in h.hub_log(), 10)
        a = h.agent()
        # 1
        h.answers = ["session"]
        a.call(1, "harness__zap", {"window": "w-1"})
        if (a.answer(1) or {}).get("result", {}).get("isError"):
            failures.append("the session grant")
        # 2
        a.call(2, "harness__sleep", {"ms": 4000})
        wait(lambda: any(n == "sleep" for n, _ in h.calls), 3)
        h.answers = [None]  # (left up)
        n = len(h.questions)
        a.call(3, "harness__zap", {"window": "w-3"})
        wait(lambda: len(h.questions) > n, 3)
        a.call(4, "harness__zap", {"window": "w-4"})
        time.sleep(0.2)
        closed = len(h.closed)
        h.set_stopped(True)
        r2, r3, r4 = a.answer(2), a.answer(3), a.answer(4)
        if "may or may not have taken effect" not in text(r2):
            failures.append(f"the running call: {r2}")
        if "Stopped by the user" not in text(r3) or "Stopped by the user" not in text(r4):
            failures.append(f"the asked and waiting calls: {r3} {r4}")
        if not wait(lambda: len(h.cancelled) > 0, 2):
            failures.append("the running call's provider wasn't asked to stop")
        if len(h.closed) != closed:
            failures.append("the hub withdrew questions the compositor had closed itself")
        # 3
        n = len(h.questions)
        a.call(5, "harness__echo", {"text": "hi"})
        a.call(6, "harness__zap", {"window": "w-1"})
        a.call(7, "harness__run", {"command": "true"})
        r5, r6, r7 = a.answer(5), a.answer(6), a.answer(7)
        if (r5 or {}).get("result", {}).get("isError"):
            failures.append(f"a read call while stopped: {r5}")
        if "Stopped by the user" not in text(r6) or "Stopped by the user" not in text(r7) or \
                len(h.questions) != n:
            failures.append(f"acting while stopped: {r6} {r7}, asked {len(h.questions) - n}")
        # 4 (the same hub: its grants revoked, not lost to a restart)
        h.set_stopped(False)
        time.sleep(0.3)
        n = len(h.questions)
        h.answers = ["deny"]
        a.call(9, "harness__zap", {"window": "w-1"})
        a.answer(9)
        if len(h.questions) != n + 1:
            failures.append("after resuming, a revoked grant still covered a call")
        a.close()
        # 5
        h.set_stopped(True)
        time.sleep(0.2)
        h.restart()
        wait(lambda: h.hub_log().count("org.test.Harness: 4 tools") >= 2, 10)
        a = h.agent()
        a.call(8, "harness__zap", {"window": "w-1"})
        if "Stopped by the user" not in text(a.answer(8)):
            failures.append("a restarted hub didn't keep the stop")
        h.set_stopped(False)
        time.sleep(0.2)
        a.close()
        # 6
        time.sleep(0.2)
        stops = [l for l in h.audit() if l.get("event") == "stop"]
        what = [l.get("what") for l in stops]
        if "stopped" not in what or "resumed" not in what or \
                not any(l.get("grants", 0) >= 1 and l.get("calls", 0) >= 3 for l in stops):
            failures.append(f"the audit: {stops}")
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
