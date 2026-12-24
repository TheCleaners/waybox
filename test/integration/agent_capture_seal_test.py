#!/usr/bin/env python3
"""Integration test: the hub trusts a capture only when it's sealed
(doc/agent-tools.md, "The hub's own tools"): with a stand-in compositor
(agent_harness.py) whose Capture hands back a PNG in a memfd, sealed or
not. Preset=full, so the call runs unasked.

1. unsealed: refused, no image (a compositor's image that could still
   change under the hub isn't read);
2. sealed: the image, as MCP image content.

Usage: agent_capture_seal_test.py <hub> <compositor interface XML>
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
    from agent_harness import Harness
except ImportError:
    print("SKIP: python3-gi not found", file=sys.stderr)
    sys.exit(77)


def main():
    hub, xml = sys.argv[1:3]
    if not hasattr(os, "memfd_create"):
        print("SKIP: no memfd_create", file=sys.stderr)
        return 77
    work = tempfile.mkdtemp(prefix="waybox-captureseal-", dir="/tmp")
    sysdir = os.path.join(work, "etc", "agents", "tools")
    os.makedirs(sysdir)
    with open(os.path.join(sysdir, "settings.ini"), "w") as f:
        f.write("[Agent Tools]\nPreset=full\n")
    h = Harness(hub, work, xml, capture="unsealed")
    failures = []
    try:
        end = time.time() + 10
        while time.time() < end and "listening for agents" not in h.hub_log():
            time.sleep(0.05)
        a = h.agent()
        # 1
        a.call(1, "desktop__capture_window", {"window": "w-1"})
        r = a.answer(1) or {}
        images = [c for c in r.get("result", {}).get("content", []) if c.get("type") == "image"]
        if images or "wasn't sealed" not in json.dumps(r):
            failures.append(f"an unsealed capture: {json.dumps(r)[:300]}")
        # 2
        h.capture = "sealed"
        a.call(2, "desktop__capture_window", {"window": "w-1"})
        r = a.answer(2) or {}
        images = [c for c in r.get("result", {}).get("content", []) if c.get("type") == "image"]
        if len(images) != 1 or images[0].get("mimeType") != "image/png":
            failures.append(f"a sealed capture: {json.dumps(r)[:300]}")
        a.close()
    finally:
        h.stop()
    if failures:
        for f in failures:
            print("FAIL:", f, file=sys.stderr)
        print(h.hub_log()[-2000:], file=sys.stderr)
        return 1
    shutil.rmtree(work, ignore_errors=True)
    print("ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
