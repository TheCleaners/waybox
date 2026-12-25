#!/usr/bin/env python3
"""A stand-in MCP server whose tool list is a file's (LIST_TOOLS: the
tools/list result, JSON text sent as it is, so its whitespace counts; or
{"endless": BYTES}: pages of that size, never a last one), read at each
listing. A call to a tool answers "ran NAME"; to "wait", nothing until the
file LIST_GO exists.
"""
import json
import os
import sys
import threading
import time

lock = threading.Lock()


def send(rid, result):
    with lock:
        sys.stdout.write('{"jsonrpc":"2.0","id":%s,"result":%s}\n' % (json.dumps(rid), result))
        sys.stdout.flush()


def ran(rid, name):
    if name == "wait":
        while not os.path.exists(os.environ["LIST_GO"]):
            time.sleep(0.05)
    send(rid, json.dumps({"content": [{"type": "text", "text": "ran " + name}]}))


pages = 0
for line in sys.stdin:
    msg = json.loads(line)
    rid, method = msg.get("id"), msg.get("method")
    if rid is None:
        continue  # (notifications)
    if method == "initialize":
        send(rid, json.dumps({"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                              "serverInfo": {"name": "list", "version": "1"}}))
    elif method == "tools/list":
        with open(os.environ["LIST_TOOLS"]) as f:
            text = " ".join(f.read().splitlines())
        size = json.loads(text).get("endless")
        if size is not None:
            pages += 1
            text = json.dumps({"tools": [{"name": f"t{pages}", "description": "x" * size,
                                          "inputSchema": {"type": "object"}}], "nextCursor": "more"})
        send(rid, text)
    elif method == "tools/call":
        threading.Thread(target=ran, args=(rid, msg["params"]["name"]), daemon=True).start()
    else:
        with lock:
            print(json.dumps({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "no"}}), flush=True)
