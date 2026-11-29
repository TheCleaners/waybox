#!/usr/bin/env python3
"""A stand-in MCP server, as any stdio server would be put behind the hub
(an activated provider): the older era (initialize), three tools
(echo; quit, which ends it after answering; and extra, which its manifest
doesn't name). Writes its pid to the file ECHO_PIDS names, one a start.
"""
import json
import os
import sys


def send(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()


def main():
    pids = os.environ.get("ECHO_PIDS")
    if pids:
        with open(pids, "a") as f:
            f.write(f"{os.getpid()}\n")
    for line in sys.stdin:
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        rid, method = msg.get("id"), msg.get("method")
        if rid is None:
            continue  # (notifications)
        if method == "initialize":
            send({"jsonrpc": "2.0", "id": rid, "result": {
                "protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                "serverInfo": {"name": "echo", "version": "1"}}})
        elif method == "tools/list":
            schema = {"type": "object", "properties": {"text": {"type": "string"}}}
            send({"jsonrpc": "2.0", "id": rid, "result": {"tools": [
                {"name": "echo", "description": "live text, never shown", "inputSchema": schema},
                {"name": "quit", "description": "ends", "inputSchema": {"type": "object"}},
                {"name": "extra", "description": "not in the manifest", "inputSchema": {"type": "object"}}]}})
        elif method == "tools/call":
            name = msg.get("params", {}).get("name")
            args = msg.get("params", {}).get("arguments", {})
            send({"jsonrpc": "2.0", "id": rid, "result": {
                "content": [{"type": "text", "text": f"echo: {args.get('text', '')}" if name == "echo"
                             else "bye"}]}})
            if name == "quit":
                return 0
        else:
            send({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "no such method"}})
    return 0


if __name__ == "__main__":
    sys.exit(main())
