#!/usr/bin/env python3
"""A stand-in agent hub for the providers the compositor hosts (scripts'
tools): what Waybox starts as WAYBOX_AGENT_HUB, on the compositor
interface's socket (AGENT_COMPOSITOR_FD), as peer-to-peer D-Bus.

It runs the commands appended to the file STANDIN_CMDS names, one JSON
object a line, each with a "seq", and appends each answer (with that
"seq") to the file STANDIN_OUT names:
  {"do": "list"}                    ListProviders: {"providers": [[id, manifest], ...]}
  {"do": "open", "id": ID}          OpenProvider: {"ok": true}, or {"error": NAME}
  {"do": "mcp", "id": ID, "method": M, "params": {...}}
                                    an MCP request on ID's socket ("compositor":
                                    the compositor's own tools'): {"reply": ...}
  {"do": "eof", "id": ID}           whether ID's socket was closed: {"eof": bool}
Unasked: {"hello": INFO} first, {"event": "ProvidersChanged"} for each
signal, {"event": "closed"} when the compositor closes the connection.
"""
import json
import os
import socket
import sys

import gi
gi.require_version("Gio", "2.0")
from gi.repository import Gio, GLib  # noqa: E402

PATH = "/org/freedesktop/AgentCompositor1"
IFACE = "org.freedesktop.AgentCompositor1"
META = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
        "io.modelcontextprotocol/clientCapabilities": {}}
out = open(os.environ["STANDIN_OUT"], "a", buffering=1)


def say(obj):
    out.write(json.dumps(obj) + "\n")


def plain(v):
    """A GVariant's unpacked value, as JSON takes it."""
    if isinstance(v, dict):
        return {k: plain(x) for k, x in v.items()}
    if isinstance(v, (list, tuple)):
        return [plain(x) for x in v]
    return v


def main():
    sock = Gio.Socket.new_from_fd(int(os.environ["AGENT_COMPOSITOR_FD"]))
    stream = sock.connection_factory_create_connection()
    conn = Gio.DBusConnection.new_sync(
        stream, None, Gio.DBusConnectionFlags.AUTHENTICATION_CLIENT, None, None)
    loop = GLib.MainLoop()
    conn.connect("closed", lambda *a: (say({"event": "closed"}), loop.quit()))
    conn.signal_subscribe(None, IFACE, "ProvidersChanged", PATH, None, Gio.DBusSignalFlags.NONE,
                          lambda *a: say({"event": "ProvidersChanged"}))
    r = conn.call_sync(None, PATH, IFACE, "Hello",
                       GLib.Variant("(ua{sv})", (1, {"version": GLib.Variant("s", "stand-in")})),
                       GLib.VariantType("(ua{sv})"), Gio.DBusCallFlags.NONE, 5000, None)
    say({"hello": plain(r.unpack()[1])})

    sockets = {}
    tools_fd = os.environ.get("AGENT_COMPOSITOR_TOOLS_FD")
    if tools_fd:
        sockets["compositor"] = socket.socket(fileno=int(tools_fd))
    bufs = {}
    next_id = [1]

    def mcp(sid, method, params):
        s = sockets[sid]
        rid = next_id[0]
        next_id[0] += 1
        p = dict(params)
        p["_meta"] = META
        s.sendall((json.dumps({"jsonrpc": "2.0", "id": rid, "method": method, "params": p})
                   + "\n").encode())
        s.settimeout(10)
        buf = bufs.get(sid, b"")
        while True:
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                msg = json.loads(line)
                if msg.get("id") == rid:
                    bufs[sid] = buf
                    return msg
            chunk = s.recv(65536)
            if not chunk:
                bufs[sid] = buf
                return {"eof": True}
            buf += chunk

    def run(cmd):
        do = cmd["do"]
        if do == "list":
            r = conn.call_sync(None, PATH, IFACE, "ListProviders", None,
                               GLib.VariantType("(a(ss))"), Gio.DBusCallFlags.NONE, 5000, None)
            return {"providers": plain(r.unpack()[0])}
        if do == "open":
            try:
                r, fds = conn.call_with_unix_fd_list_sync(
                    None, PATH, IFACE, "OpenProvider", GLib.Variant("(s)", (cmd["id"],)),
                    GLib.VariantType("(h)"), Gio.DBusCallFlags.NONE, 5000, None, None)
            except GLib.Error as e:
                return {"error": Gio.DBusError.get_remote_error(e)}
            sockets[cmd["id"]] = socket.socket(fileno=fds.get(r.unpack()[0]))
            bufs[cmd["id"]] = b""
            return {"ok": True}
        if do == "mcp":
            return {"reply": mcp(cmd["id"], cmd["method"], cmd.get("params", {}))}
        if do == "eof":
            s = sockets[cmd["id"]]
            s.settimeout(3)
            try:
                return {"eof": s.recv(65536) == b""}
            except (socket.timeout, OSError):
                return {"eof": False}
        return {"error": "unknown command"}

    cmds_path = os.environ["STANDIN_CMDS"]
    done = [0]

    def poll():
        try:
            lines = open(cmds_path).read().splitlines()
        except OSError:
            return True
        for line in lines[done[0]:]:
            done[0] += 1
            if not line.strip():
                continue
            cmd = json.loads(line)
            try:
                answer = run(cmd)
            except Exception as e:  # noqa: BLE001 (said, for the test to see)
                answer = {"exception": repr(e)}
            answer["seq"] = cmd["seq"]
            say(answer)
        return True
    GLib.timeout_add(50, poll)
    loop.run()


if __name__ == "__main__":
    sys.exit(main())
