#!/usr/bin/env python3
"""A stand-in assistant started for a question (agent_ask_hub_test.py): as
an Ask= command runs it, with the question as its last argument and, when
started with a ticket, AGENT_TOOLS_ASK in its environment. It connects
through the shim with its binding's token (one connection: a ticket's
grant is that connection's) and writes what it could do:

  {"ticket": bool, "window": ID, "tools": [...], "asked": capture's answer,
   "other": the answer for another window}

Usage: ask_assistant.py <out.json> <shim> <token file> <question>
"""
import json
import os
import re
import subprocess
import sys

META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}


def main():
    out, shim, token, question = sys.argv[1:5]
    m = re.search(r"window ([0-9a-f]{16,})", question)
    window = m.group(1) if m else ""
    p = subprocess.Popen([shim, "--token-file", token], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                         text=True)
    n = [0]

    def call(method, params):
        n[0] += 1
        p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": n[0], "method": method,
                                  "params": dict(params, _meta=META)}) + "\n")
        p.stdin.flush()
        while True:
            line = p.stdout.readline()
            if not line:
                return {}
            msg = json.loads(line)
            if msg.get("id") == n[0]:
                return msg

    listed = call("tools/list", {})
    tools = [t["name"] for t in listed.get("result", {}).get("tools", [])]
    windows = call("tools/call", {"name": "waybox__list_windows", "arguments": {}}).get(
        "result", {}).get("structuredContent", {}).get("windows", [])
    other = next((w["id"] for w in windows if w["id"] != window), None)
    asked = call("tools/call", {"name": "desktop__capture_window", "arguments": {"window": window}})
    elsewhere = call("tools/call", {"name": "desktop__capture_window", "arguments": {"window": other}}) \
        if other else {}
    p.stdin.close()
    p.wait(timeout=10)
    with open(out, "w") as f:
        json.dump({"ticket": bool(os.environ.get("AGENT_TOOLS_ASK")), "window": window, "tools": tools,
                   "asked": asked, "other": elsewhere}, f)


if __name__ == "__main__":
    sys.exit(main())
