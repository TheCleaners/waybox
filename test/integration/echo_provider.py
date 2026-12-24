#!/usr/bin/env python3
"""A stand-in MCP server, as any stdio server would be put behind the hub
(an activated provider): the older era (initialize), three tools
(echo; quit, which ends it after answering; and extra, which its manifest
doesn't name). Writes its pid to the file ECHO_PIDS names, one a start;
reads ECHO_VARIANT (a file): "2" lists echo with an argument more; "3"
gives echo another live description (which agents never see). Echo
with text starting "fail" answers an error that says the text back (as
providers' errors may echo their arguments).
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
            schema = {"type": "object", "properties": {"text": {"type": "string", "description": "what to say back",
                                                                 "pattern": "^[^!]*$"}}}
            variant = os.environ.get("ECHO_VARIANT")
            which = open(variant).read().strip() if variant and os.path.exists(variant) else ""
            if which == "2":
                schema["properties"]["loud"] = {"type": "boolean", "description": "shout it"}
            live = "another live text, never shown" if which == "3" else "live text, never shown"
            send({"jsonrpc": "2.0", "id": rid, "result": {"tools": [
                {"name": "echo", "description": live, "inputSchema": schema},
                # (its argument by reference, as Pydantic writes them; a format: a hint)
                {"name": "quit", "description": "ends", "inputSchema": {
                    "type": "object", "properties": {"when": {"$ref": "#/$defs/When"}},
                    "$defs": {"When": {"type": "string", "format": "date-time", "description": "when to end"}}}},
                {"name": "extra", "description": "not in the manifest", "inputSchema": {"type": "object"}}]}})
        elif method == "tools/call":
            name = msg.get("params", {}).get("name")
            args = msg.get("params", {}).get("arguments", {})
            if name == "echo" and str(args.get("text", "")).startswith("fail"):
                send({"jsonrpc": "2.0", "id": rid, "error": {
                    "code": -32000, "message": f"can't say {args['text']!r} ({args['text']})"}})
                continue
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
