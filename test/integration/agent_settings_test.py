#!/usr/bin/env python3
"""Integration test: the user's settings, watched, with raises confirmed
through the compositor (doc/agent-tools.md, "How raises wait for a
confirmation"), on a stand-in compositor (agent_harness.py) playing the
user. The distribution's settings: the default preset (safe).

1. no user file: the destroy tool (harness__zap) not offered;
2. the file raises (destroy=ask): asked to confirm (kind "level", the
   line, a digest), not applied meanwhile; "Keep As Is": still not
   offered, not asked again;
3. another raise (destroy=allow): asked; "Allow": offered without asking;
   the agent told its tools changed; confirmed.ini written;
4. lowering (destroy=ask): at once, no confirmation; recorded;
5. a confirmation applies what it showed: raised to allow, then the file
   changed (Preset=full too) while it's up; "Allow" applies destroy=allow,
   and Preset=full waits for a confirmation of its own;
6. a hub restarted: the confirmed values kept; the waiting raise asked
   again;
7. the file removed: back to the defaults at once;
8. the audit: kept, raised, lowered.

Usage: agent_settings_test.py <hub> <compositor interface XML>
"""
import json
import os
import shutil
import sys
import tempfile
import time

import wbtest  # noqa: F401 (a home folder of its own)

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
try:
    from agent_harness import Harness, META
except (ImportError, ValueError):
    print("SKIP: no Python GObject bindings", file=sys.stderr)
    sys.exit(77)


def main():
    hub, xml = sys.argv[1:3]
    work = tempfile.mkdtemp(prefix="waybox-agents-", dir="/tmp")
    user = os.path.join(work, "config", "agents", "tools")
    os.makedirs(user)
    settings = os.path.join(user, "settings.ini")
    h = Harness(hub, work, xml)
    failures = []

    def wait(pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            if pred():
                return True
            time.sleep(0.02)
        return pred()

    def write(text):
        # (as an editor saves: a new file, moved over the old one)
        tmp = settings + ".new"
        with open(tmp, "w") as f:
            f.write(text)
        os.replace(tmp, settings)

    counter = [0]

    def tools():
        counter[0] += 1
        rid = f"l{counter[0]}"
        c = h.agent()
        c.send({"jsonrpc": "2.0", "id": rid, "method": "tools/list", "params": {"_meta": META}})
        r = c.answer(rid)
        c.close()
        return {t["name"]: t for t in (r or {}).get("result", {}).get("tools", [])}

    def zap():
        t = tools().get("harness__zap")
        if t is None:
            return "off"
        return "ask" if t.get("_meta", {}).get("org.freedesktop.agent/asks") else "allow"

    def confirmed():
        try:
            with open(os.path.join(work, "state", "agents", "tools", "confirmed.ini")) as f:
                return f.read()
        except OSError:
            return ""

    try:
        if not wait(lambda: "org.test.Harness: 4 tools" in h.hub_log()):
            failures.append("the hub didn't take the harness's tools")
        # 1
        if zap() != "off":
            failures.append("zap offered under safe")
        # 2
        h.confirm_answers = [False]
        write("[Levels]\ndestroy=ask\n")
        if not wait(lambda: len(h.confirms) == 1):
            failures.append("a raise wasn't sent to be confirmed")
        else:
            c = h.confirms[0]
            if c.get("kind") != "level" or not any("[Levels] destroy: default \u2192 ask" == l for l in c.get("lines", [])) \
                    or not str(c.get("digest", "")).startswith("sha256:"):
                failures.append(f"the confirmation: {c}")
        time.sleep(0.5)
        if zap() != "off":
            failures.append("a raise kept waiting applied anyway")
        write("[Levels]\ndestroy=ask\n# touched\n")
        time.sleep(0.6)
        if len(h.confirms) != 1:
            failures.append(f"asked again after Keep As Is: {len(h.confirms)}")
        # 3 (an agent listening for changes)
        listener = h.agent()
        listener.send({"jsonrpc": "2.0", "id": "sub", "method": "subscriptions/listen",
                       "params": {"notifications": {"toolsListChanged": True}, "_meta": META}})
        listener.wait(lambda ms: any(m.get("method") == "notifications/subscriptions/acknowledged"
                                     for m in ms), 5)
        h.confirm_answers = [True]
        write("[Levels]\ndestroy=allow\n")
        if not wait(lambda: len(h.confirms) == 2) or not wait(lambda: "destroy=allow" in confirmed()):
            failures.append(f"allow: confirms {len(h.confirms)}, confirmed.ini {confirmed()!r}")
        if zap() != "allow":
            failures.append(f"confirmed allow: zap {zap()}")
        if not listener.wait(lambda ms: any(m.get("method") == "notifications/tools/list_changed"
                                            for m in ms), 5):
            failures.append("the agent wasn't told its tools changed")
        listener.close()
        # 4
        write("[Levels]\ndestroy=ask\n")
        if not wait(lambda: "destroy=ask" in confirmed()) or zap() != "ask" or len(h.confirms) != 2:
            failures.append(f"lowering: {confirmed()!r}, zap {zap()}, confirms {len(h.confirms)}")
        # 5
        h.confirm_answers = [None]
        write("[Levels]\ndestroy=allow\n")
        if not wait(lambda: len(h.confirms) == 3):
            failures.append("the raise back wasn't asked")
        else:
            shown = h.confirms[2]
            if "[Levels] destroy: ask \u2192 allow" not in shown.get("lines", []):
                failures.append(f"the raise back's lines: {shown.get('lines')}")
            write("[Agent Tools]\nPreset=full\n[Levels]\ndestroy=allow\n")
            time.sleep(0.6)
            h.confirm_answers = [None]
            h.confirm_answer(shown["id"], True)
            if not wait(lambda: len(h.confirms) == 4):
                failures.append("the change made meanwhile wasn't asked on its own")
            elif [l for l in h.confirms[3].get("lines", []) if "destroy" in l] or \
                    "Preset: default \u2192 full" not in h.confirms[3].get("lines", []):
                failures.append(f"what's asked after: {h.confirms[3].get('lines')}")
            if zap() != "allow" or "Preset" in confirmed():
                failures.append(f"what was shown applied: zap {zap()}, {confirmed()!r}")
        # 6
        h.confirm_answers = [None]
        h.restart()
        wait(lambda: h.hub_log().count("org.test.Harness: 4 tools") >= 2)
        if zap() != "allow":
            failures.append("the confirmed values weren't kept across a restart")
        if not wait(lambda: len(h.confirms) == 5) or \
                "Preset: default \u2192 full" not in h.confirms[-1].get("lines", []):
            failures.append("the waiting raise wasn't asked again after a restart")
        # 7
        os.remove(settings)
        if not wait(lambda: zap() == "off"):
            failures.append(f"the file removed: zap {zap()}")
        # 8
        time.sleep(0.3)
        what = {l.get("what") for l in h.audit() if l.get("event") == "settings"}
        if not {"kept", "raised", "lowered"} <= what:
            failures.append(f"the audit: {what}")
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
