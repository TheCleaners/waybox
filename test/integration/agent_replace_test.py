#!/usr/bin/env python3
"""Integration test: a file replaced is shown as the change, and long
arguments kept in full beside the audit (doc/agent-tools.md, "A file
replaced is shown as the change", "Kept in full"), with a stand-in
compositor (agent_harness.py) whose exec tool `run` says
Replaces=text $XDG_CONFIG_HOME/harness/file.txt. Preset=trusted (exec at
ask); MaxShownArgs 4 KiB, AuditCut 256, AuditKeepMax 4 KiB.

1. the file there: the question shows the change (a unified diff, its
   hunk only), not the new file; the summary counts the lines; once: run
   with the whole new text; the audit's question line names the file and
   its digest as shown;
2. the file changed after the question was made: refused ("changed
   after"), never sent, the audit says why (file-changed);
3. no file yet: every line shown added; runs;
4. MaxShownArgs measures what's shown: a large file with a small change
   is asked about; a large change is refused unasked (too-long);
5. kept in full: an exec call's argument past AuditCut kept in
   audit.d/<call id> (0600, its secret still redacted), its SHA-256 and
   size in the lines; one past AuditKeepMax marked incomplete; an
   argument not cut keeps nothing.

Usage: agent_replace_test.py <hub> <compositor interface XML>
"""
import hashlib
import json
import os
import shutil
import stat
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
    work = tempfile.mkdtemp(prefix="waybox-agentreplace-", dir="/tmp")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=trusted\n[Tunables]\nQuestionRate=30\nInputPause=300 ms\n"
                "MaxShownArgs=4 KiB\nAuditCut=256\nAuditKeepMax=4 KiB\n")
    h = Harness(hub, work, xml)
    failures = []
    folder = os.path.join(work, "config", "harness")
    os.makedirs(folder)
    path = os.path.join(folder, "file.txt")

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.02)
        return pred()

    def text(r):
        return "".join(c.get("text", "") for c in (r or {}).get("result", {}).get("content", []))

    def put(s):
        with open(path, "w") as f:
            f.write(s)

    def call(rid, args, answers):
        """A call on a connection of its own (no flow guard): its question
        (or None) and its answer."""
        n = len(h.questions)
        h.answers = list(answers)
        ended = len([l for l in h.audit() if l.get("event") == "call"])
        a = h.agent()
        a.call(rid, "harness__run", args)
        r = a.answer(rid)
        a.close()
        # (the agent's told before the audit's line is written)
        wait(lambda: len([l for l in h.audit() if l.get("event") == "call"]) > ended)
        return (h.questions[n] if len(h.questions) > n else None), r

    try:
        if not wait(lambda: "org.test.Harness: 4 tools" in h.hub_log(), 10):
            failures.append("the hub didn't take the harness's tools")
            return 1
        before = "".join(f"line {i}\n" for i in range(1, 21))
        after = before.replace("line 10\n", "ten\n")
        # 1
        put(before)
        q, r = call(1, {"text": after}, ["once"])
        shown = (q or {}).get("arguments", "")
        summary = " ".join((q or {}).get("summary", []))
        if "@@ -7,7 +7,7 @@\n line 7\n line 8\n line 9\n-line 10\n+ten\n" not in shown or \
                "line 3" in shown or "1 lines added, 1 removed" not in summary or \
                not (q or {}).get("digest", "").startswith("sha256:"):
            failures.append(f"the change shown: {q}")
        if (r or {}).get("result", {}).get("isError") or ("run", {"text": after}) not in h.calls:
            failures.append(f"run once allowed: {r}")
        lines = [l for l in h.audit() if l.get("event") == "question" and l.get("tool") == "run"]
        rep = lines[-1].get("replaced", {}) if lines else {}
        if rep.get("file") != path or rep.get("sha256") != hashlib.sha256(before.encode()).hexdigest() or \
                rep.get("added") != 1 or rep.get("removed") != 1:
            failures.append(f"the audit's question line: {lines[-1:] }")
        # 2
        put(before)
        n = len(h.questions)
        h.answers = [None]  # (left up)
        a = h.agent()
        a.call(2, "harness__run", {"text": after + "more\n"})
        if not wait(lambda: len(h.questions) > n):
            failures.append("no question for the change")
        else:
            put(before + "edited meanwhile\n")
            h.answer_question(h.questions[n]["id"], "once")
            r = a.answer(2)
            if "changed after" not in text(r) or ("run", {"text": after + "more\n"}) in h.calls:
                failures.append(f"run against what wasn't shown: {r}")
        a.close()
        time.sleep(0.2)
        ends = [l for l in h.audit() if l.get("event") == "call" and l.get("tool") == "run"]
        if not ends or ends[-1].get("why") != "file-changed" or ends[-1].get("outcome") != "refused":
            failures.append(f"the audit of the refusal: {ends[-1:]}")
        # 3
        os.unlink(path)
        q, r = call(3, {"text": "x\ny\n"}, ["once"])
        if "@@ -0,0 +1,2 @@\n+x\n+y\n" not in (q or {}).get("arguments", "") or \
                (r or {}).get("result", {}).get("isError"):
            failures.append(f"a new file: {q} {r}")
        # 4
        big = "".join(f"row {i} of a long file\n" for i in range(400))
        put(big)
        q, r = call(4, {"text": big.replace("row 200 ", "ROW 200 ")}, ["once"])
        if q is None or (r or {}).get("result", {}).get("isError"):
            failures.append(f"a small change to a large file: {q} {r}")
        n = len(h.questions)
        q, r = call(5, {"text": big.upper()}, ["once"])
        if q is not None or "too long to show" not in text(r):
            failures.append(f"a large change: {q} {r}")
        # 5
        long_cmd = "echo " + "x" * 600
        q, r = call(6, {"command": long_cmd, "token": "s3cret"}, ["once"])
        lines = [l for l in h.audit() if l.get("tool") == "run" and l.get("args", {}).get("command", {})
                 and isinstance(l["args"]["command"], dict)]
        kept = [l.get("kept") for l in lines]
        k = kept[-1] if kept else None
        state = os.path.join(h.state_dir, "agents", "tools")
        if not k or not k.get("file", "").startswith("audit.d/c-") or \
                any(x != k for x in kept[-2:]):
            failures.append(f"kept: {kept}")
        else:
            full = os.path.join(state, k["file"])
            with open(full, "rb") as f:
                body = f.read()
            if json.loads(body) != {"command": long_cmd, "token": "<redacted>"} or \
                    hashlib.sha256(body).hexdigest() != k.get("sha256") or k.get("bytes") != len(body) or \
                    stat.S_IMODE(os.stat(full).st_mode) != 0o600 or \
                    stat.S_IMODE(os.stat(os.path.dirname(full)).st_mode) != 0o700:
                failures.append(f"the kept file: {body[:80]} {k}")
        q, r = call(7, {"command": "echo " + "y" * 5000}, ["once"])
        last = [l for l in h.audit() if l.get("tool") == "run"][-1]
        if last.get("kept", {}).get("incomplete") is not True or "file" in last.get("kept", {}):
            failures.append(f"past AuditKeepMax: {last.get('kept')}")
        q, r = call(8, {"command": "true"}, ["once"])
        last = [l for l in h.audit() if l.get("tool") == "run"][-1]
        if "kept" in last:
            failures.append(f"nothing cut, nothing kept: {last}")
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
