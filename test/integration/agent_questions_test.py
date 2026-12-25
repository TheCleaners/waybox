#!/usr/bin/env python3
"""Integration test: questions and grants in the hub (doc/agent-tools.md,
"Consent"), with a stand-in compositor (agent_harness.py) that plays the
user's answers. The distribution's settings set Preset=trusted (destroy
and exec at ask); small tunables keep it quick.

1. tools/list: ask-level tools offered, marked org.freedesktop.agent/asks;
2. a destroy call asks: the question (tool, sensitivity, the scopes, open
   with the arguments, the window, a digest, the agent's stated purpose);
   denied: the agent told "declined", nothing run;
3. once: runs; the next call asks again;
4. this session: runs, and covers the next call for the same window, not
   another window; a call with its OnceOnly argument set (force) is asked
   each time anyway, "once" its only scope;
5. exec: offered once only; a secret shown as a placeholder;
6. two calls at once: one question at a time, the second asked after;
7. unanswered: progress meanwhile, withdrawn at QuestionTimeout, denied;
8. the agent cancels while asked: the question withdrawn; also before
   the compositor's Ask has replied (withdrawn once it does);
9. the user away: denied at once, not asked;
10. "stop asking": that tool denied unasked from then on;
11. QuestionRate: past it, refused unasked;
12. a user's own raise waits for a confirmation (Preset=full from their
    file, not confirmed): destroy still asks; their lowering applies at
    once (read=off);
13. the audit: questions, grants, asked-allowed and asked-denied.

Usage: agent_questions_test.py <hub> <compositor interface XML>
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
    work = tempfile.mkdtemp(prefix="waybox-agentq-", dir="/tmp")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n[Tunables]\nQuestionTimeout=1500 ms\n"
                "ProgressInterval=200 ms\nQuestionRate=12\nInputPause=300 ms\n")
    h = Harness(hub, work, xml)
    failures = []

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.02)
        return pred()

    def result_text(r):
        return ((r or {}).get("result", {}).get("content") or [{}])[0].get("text", "")

    try:
        if not wait(lambda: "org.test.Harness: 4 tools" in h.hub_log()):
            failures.append("the hub didn't take the harness's tools")
            return 1
        a = h.agent()
        # 1
        a.send({"jsonrpc": "2.0", "id": "l", "method": "tools/list",
                "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                     "io.modelcontextprotocol/clientCapabilities": {}}}})
        tools = {t["name"]: t for t in (a.answer("l") or {}).get("result", {}).get("tools", [])}
        if set(tools) != {"harness__sleep", "harness__echo", "harness__zap", "harness__run"} or \
                tools["harness__zap"].get("_meta", {}).get("org.freedesktop.agent/asks") is not True or \
                "_meta" in tools["harness__echo"]:
            failures.append(f"tools/list at trusted: {list(tools)}")
        # 2
        n = len(h.questions)
        h.answers = ["deny"]
        a.send({"jsonrpc": "2.0", "id": 1, "method": "tools/call",
                "params": {"name": "harness__zap", "arguments": {"window": "w-1"},
                           "_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                     "io.modelcontextprotocol/clientCapabilities": {},
                                     "org.freedesktop.agent/purpose": "tidying up"}}})
        r = a.answer(1)
        q = h.questions[n] if len(h.questions) > n else {}
        if q.get("tool") != "zap" or q.get("sensitivity") != "destroy" or \
                q.get("scopes") != ["once", "session", "timed"] or q.get("expanded") is not True or \
                q.get("window") != "w-1" or not q.get("digest", "").startswith("sha256:") or \
                q.get("agent_purpose") != "tidying up" or q.get("provider") != "Harness" or \
                q.get("input_pause_ms") != 300 or q.get("tool_title") != "Zap a window":
            failures.append(f"the question: {q}")
        if "declined" not in result_text(r) or ("zap", {"window": "w-1"}) in h.calls:
            failures.append(f"denied: {r}")
        # 3
        h.answers = ["once", "deny"]
        a.call(2, "harness__zap", {"window": "w-1"})
        r2 = a.answer(2)
        a.call(3, "harness__zap", {"window": "w-1"})
        r3 = a.answer(3)
        if r2 is None or r2.get("result", {}).get("isError") or "declined" not in result_text(r3):
            failures.append(f"once, then asked again: {r2} {r3}")
        # 3b (long arguments cut at a character, wherever it falls: the question
        # still asked, its text whole)
        for i, pad in enumerate(("", "x", "xx")):
            n = len(h.questions)
            h.answers = ["deny"]
            m = h.agent()
            m.call(30, "harness__zap", {"window": pad + "\u65e5" * 80})
            r30 = m.answer(30)
            m.close()
            line = (h.questions[n].get("summary") or [""])[0] if len(h.questions) > n else ""
            if "declined" not in result_text(r30) or not line.endswith("\u65e5\u2026"):
                failures.append(f"a long argument ({i}): {line!r}, {r30}")
        # 4
        n = len(h.questions)
        h.answers = ["session"]
        a.call(4, "harness__zap", {"window": "w-2"})
        a.answer(4)
        a.call(5, "harness__zap", {"window": "w-2"})
        r5 = a.answer(5)
        asked = len(h.questions) - n
        h.answers = ["deny"]
        a.call(6, "harness__zap", {"window": "w-3"})
        r6 = a.answer(6)
        if asked != 1 or r5 is None or r5.get("result", {}).get("isError") or "declined" not in result_text(r6):
            failures.append(f"a session grant, per window: asked {asked}, {r5}, {r6}")
        # 4b (OnceOnly: force asked each time, once only, whatever the grant)
        n = len(h.questions)
        h.answers = ["once", "once"]
        a.call(41, "harness__zap", {"window": "w-2", "force": True})
        r41 = a.answer(41)
        a.call(42, "harness__zap", {"window": "w-2", "force": True})
        r42 = a.answer(42)
        qs = h.questions[n:]
        if len(qs) != 2 or any(q.get("scopes") != ["once"] for q in qs) or \
                (r41 or {}).get("result", {}).get("isError") or (r42 or {}).get("result", {}).get("isError"):
            failures.append(f"OnceOnly: {[q.get('scopes') for q in qs]}, {r41}, {r42}")
        # 5 (a connection of its own: this one has read untrusted results,
        # so the flow guard would ask instead: agent_flow)
        n = len(h.questions)
        h.answers = ["deny"]
        fresh = h.agent()
        fresh.call(7, "harness__run", {"command": "true", "token": "s3cret"})
        fresh.answer(7)
        fresh.close()
        q = h.questions[n] if len(h.questions) > n else {}
        if q.get("scopes") != ["once"] or "s3cret" in str(q) or "<secret, 6 characters>" not in q.get("arguments", ""):
            failures.append(f"exec's question: {q}")
        # 6
        n = len(h.questions)
        h.answers = []  # (none yet: both calls go out, one question shows)
        a.call(8, "harness__zap", {"window": "w-8"}, progress_token="p-8")
        a.call(9, "harness__zap", {"window": "w-9"})
        wait(lambda: len(h.questions) > n, 2)
        time.sleep(0.3)
        if len(h.questions) - n != 1:
            failures.append(f"two calls: {len(h.questions) - n} questions at once")
        # 7 (the first goes unanswered: withdrawn at QuestionTimeout)
        r8 = a.answer(8, 4)
        # (the hub answers the agent and closes the question in calls of
        # their own: the close may come a moment after the answer)
        wait(lambda: h.closed, 2)
        progress = [m for m in a.messages if m.get("method") == "notifications/progress"
                    and m["params"].get("progressToken") == "p-8"]
        if "No answer" not in result_text(r8) or not h.closed or len(progress) < 3:
            failures.append(f"unanswered: {r8}, closed {h.closed}, {len(progress)} progress")
        # (the second is asked once the first is done: answered deny now)
        wait(lambda: len(h.questions) - n == 2, 3)
        if len(h.questions) - n != 2:
            failures.append("the waiting call wasn't asked after")
        h.answers = []
        # 8
        closed = len(h.closed)
        a.cancel(9)
        if not wait(lambda: len(h.closed) > closed, 2):
            failures.append("a cancelled call's question wasn't withdrawn")
        # 8b (cancelled before the compositor's Ask even replied)
        h.ask_delay_ms = 500
        n = len(h.questions)
        a.call(91, "harness__zap", {"window": "w-91"})
        wait(lambda: len(h.questions) > n, 2)
        a.cancel(91)
        if not wait(lambda: h.questions[n]["id"] in h.closed, 3):
            failures.append("a question whose call was cancelled before Ask replied stayed up")
        h.ask_delay_ms = 0
        # 9
        h.set_away(True)
        time.sleep(0.2)
        n = len(h.questions)
        a.call(10, "harness__zap", {"window": "w-10"})
        r10 = a.answer(10)
        if "away" not in result_text(r10) or len(h.questions) != n:
            failures.append(f"away: {r10}")
        h.set_away(False)
        time.sleep(0.2)
        # 10
        h.answers = [("deny", {"stop_asking": True})]
        a.call(11, "harness__run", {"command": "x"})
        a.answer(11)
        n = len(h.questions)
        a.call(12, "harness__run", {"command": "y"})
        r12 = a.answer(12)
        if "not to be asked" not in result_text(r12) or len(h.questions) != n:
            failures.append(f"stop asking: {r12}")
        # 10b: keep denying for a while (stop_until): denied unasked, then asked again
        h.answers = [("deny", {"stop_asking": True, "stop_until": int(time.time()) + 2}), "deny"]
        a.call(13, "harness__zap", {"window": "w-13"})
        a.answer(13)
        n = len(h.questions)
        a.call(14, "harness__zap", {"window": "w-14"})
        r14 = a.answer(14)
        if "for a while" not in result_text(r14) or len(h.questions) != n:
            failures.append(f"keep denying for a while: {r14}")
        time.sleep(2.2)
        a.call(15, "harness__zap", {"window": "w-15"})
        r15 = a.answer(15)
        # (past it: asked, or refused by the question budget this test spent; not
        # denied unasked)
        if "for a while" in result_text(r15) or "not to be asked" in result_text(r15):
            failures.append(f"keep denying for a while: still denied once it ended: {result_text(r15)}")
        # 11 (a new agent: its own count)
        b = h.agent()
        h.answers = ["deny"] * 20
        got = []
        for i in range(14):
            b.call(100 + i, "harness__zap", {"window": f"r-{i}"})
            got.append(b.answer(100 + i))
        if not any("QuestionRate" in result_text(x) for x in got):
            failures.append("QuestionRate: none refused")
        b.close()
        a.close()
        # 12 (a hub reading the user's file: restarted)
        user = os.path.join(work, "config", "agents", "tools")
        os.makedirs(user, exist_ok=True)
        with open(os.path.join(user, "settings.ini"), "w") as f:
            f.write("[Agent Tools]\nPreset=full\n[Levels]\nread=off\n")
        h.restart()
        wait(lambda: h.hub_log().count("org.test.Harness: 4 tools") >= 2)
        c = h.agent()
        c.send({"jsonrpc": "2.0", "id": "l2", "method": "tools/list",
                "params": {"_meta": {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                                     "io.modelcontextprotocol/clientCapabilities": {}}}})
        tools = {t["name"]: t for t in (c.answer("l2") or {}).get("result", {}).get("tools", [])}
        if "harness__echo" in tools or "_meta" not in tools.get("harness__zap", {}):
            failures.append(f"the user's settings: {list(tools)}")
        c.close()
        # 13
        time.sleep(0.3)
        events = [l.get("event") for l in h.audit()]
        decisions = {l.get("decision") for l in h.audit() if l.get("event") == "call"}
        if "question" not in events or "grant" not in events or \
                not {"asked-allowed", "asked-denied"} <= decisions:
            failures.append(f"the audit: {set(events)} {decisions}")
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
