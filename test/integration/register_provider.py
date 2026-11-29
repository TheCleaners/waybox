#!/usr/bin/env python3
"""A stand-in registering provider (agent_register_test.py): a program
that runs anyway, connecting to the hub's registration socket, naming its
manifest's Id (and its token, if given a file), then serving MCP on that
socket (the older era): one tool, "hello", which answers with its text.
Writes the hub's answer to its handshake, as a line, to <out>; ends when
the hub closes the connection.

Usage: register_provider.py <socket> <id> <token file or -> <out>
"""
import json
import socket
import sys


def main():
    path, pid, token_file, out = sys.argv[1:5]
    hs = {"agent-tools-provider": 1, "id": pid}
    if token_file != "-":
        try:
            hs["token"] = open(token_file).read().strip()
        except OSError:
            hs["token"] = "no-such-token"
    s = socket.socket(socket.AF_UNIX)
    s.connect(path)
    s.sendall((json.dumps(hs) + "\n").encode())
    f = s.makefile("r")
    answer = f.readline()
    with open(out, "a") as o:
        o.write(answer if answer.endswith("\n") else answer + "\n")
    if not json.loads(answer or "{}").get("ok"):
        return 0
    for line in f:
        try:
            msg = json.loads(line)
        except ValueError:
            continue
        rid, method = msg.get("id"), msg.get("method")
        if rid is None:
            continue
        if method == "initialize":
            result = {"protocolVersion": "2025-11-25", "capabilities": {"tools": {}},
                      "serverInfo": {"name": "reg", "version": "1"}}
        elif method == "tools/list":
            result = {"tools": [{"name": "hello", "description": "live",
                                 "inputSchema": {"type": "object",
                                                 "properties": {"text": {"type": "string"}}}}]}
        elif method == "tools/call":
            text = msg.get("params", {}).get("arguments", {}).get("text", "")
            result = {"content": [{"type": "text", "text": f"hello: {text}"}]}
        else:
            s.sendall((json.dumps({"jsonrpc": "2.0", "id": rid, "error": {"code": -32601, "message": "no"}})
                       + "\n").encode())
            continue
        s.sendall((json.dumps({"jsonrpc": "2.0", "id": rid, "result": result}) + "\n").encode())
    return 0


if __name__ == "__main__":
    sys.exit(main())
